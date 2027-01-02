/*
 * "CarPlay settings" entry in Connection manager -> Options (drawer 2500001) and
 * submenu screen 2500140 (cMOPTABOUTCARPLAY) with:
 *   1. Spatial Audio      (checkbox -> KEY_SPATIAL 1001, spatial=0|1, CMD_SPATIAL; external amp only)
 *   2. UpMix              (3-choice: Off | Normal | Intense -> KEY_UPMIX 1000, upmix=0..2, CMD_UPMIX; external amp only)
 *   3. CarPlay on Cluster (checkbox: On | Off -> KEY_ALTSCREEN 1002, altscreen=0|1, CMD_ALT_CFG)
 *   4. Position           (3-choice: Left | Center | Right -> KEY_ALT_LAYOUT 1004, alt_layout=0..2, CMD_ALT_CFG)
 *   5. Route Guidance     (checkbox: On | Off -> KEY_RGI_ENABLED 1005, rgi=0|1; unlocks rows 6..8)
 *   6. CarPlay Map Cards  (2-choice: Hide when guiding | Always show -> KEY_ALT_URL 1003, alt_url=0|1, CMD_ALT_CFG)
 *   7. Turn Preview       (3-choice: Always next turn | Straight arrow when far | Hidden -> KEY_RGI_FAR 1006, rgi_far=0|1|2)
 *   8. Preview Timing     (3-choice: Early | Medium | Late -> KEY_RGI_FAR_TIMING 1026, rgi_far_timing=0|1|2)
 *   8. Cockpit Turn Card  (2-choice: Always visible | Auto-hide when far -> KEY_RGI_VC 1007, rgi_vc=0|1)
 *   +  Speed Limit Sign   (3-choice: Off | On | Follow iPhone -> KEY_ALT_SPEED_LIMIT 1055, CMD_ALT_CFG byte 5; #196)
 *   +  Traffic (experimental) (2-choice: Off | On -> KEY_ALT_TRAFFIC 1056, CMD_ALT_CFG byte 6; #218)
 * Each row carries a native MMI Infoline hint shown on focus.
 *
 * Stored in the stock HMI persistence (IStorageAccess, namespace 1009) and flushed
 * to flash on every write through FlushValuesDict.register().
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.connectivity;

import com.luka.carplay.applinks.AppLinksManager;
import com.luka.carplay.applinks.CarPlayPresetHandler;
import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.core.AltScreenModule;
import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.core.TransportDevicePolicy;
import com.luka.carplay.framework.Log;
import com.luka.carplay.input.ConsoleKeyCarPlay;
import com.luka.carplay.input.CursorPad;
import com.luka.carplay.rgd.RouteGuidance;
import com.luka.carplay.tone.DolbyAtmosIcon;
import com.luka.carplay.tone.SoundControlUi;
import com.luka.carplay.tone.SoundProcessingProfiles;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.HMIService;
import de.audi.atip.hmi.IDrawerContextConnectivity;
import de.audi.atip.hmi.event.EventDispatcher;
import de.audi.atip.hmi.event.RunnableEvent;
import de.audi.atip.hmi.model.AbstractModelBank;
import de.audi.atip.hmi.model.ChoiceModel;
import de.audi.atip.hmi.model.HMIModel;
import de.audi.atip.hmi.model.listener.DefaultChoiceListener;
import de.audi.atip.hmi.view.HMIView;
import de.audi.atip.hmi.view.IDrawerController;
import de.audi.atip.hmi.view.IPartialPopupController;
import de.audi.atip.hmi.view.Screen;
import de.audi.atip.interapp.audio.AmplifierListener;
import de.audi.atip.model.ConnectivityModelBank;
import de.audi.atip.storage.IStorageAccess;
import de.audi.tghu.connectivity.hmi.evohigh.ConnectivityScreenFactory;
import de.audi.tghu.connectivity.hmi.evohigh.FontFactory;
import de.audi.tghu.storage.FlushValuesDict;
import de.esolutions.hmi.widgets.audi.base.AbstractScreenWidget;
import de.esolutions.hmi.widgets.audi.base.AbstractWidget;
import de.esolutions.hmi.widgets.audi.base.InitializationContext;
import de.esolutions.hmi.widgets.audi.base.ScreenMainArea;
import de.esolutions.hmi.widgets.audi.base.widgets.AbstractWidgetController;
import de.esolutions.hmi.widgets.audi.evo.InstructionTextContoller;
import de.esolutions.hmi.widgets.audi.evo.PropertyObject;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.AbstractRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.CompositeRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.FocusCursorRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.MultiLineLabelRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.PartialPopupGlassplateRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.PartialPopupRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.menu.MenuRendererHigh;
import de.esolutions.hmi.widgets.audi.base.StringUtility;
import de.esolutions.hmi.widgets.audi.evo.widgets.ContainerController;
import de.esolutions.hmi.widgets.audi.evo.widgets.DrawerController;
import de.esolutions.hmi.widgets.audi.evo.widgets.FocusCursorController;
import de.esolutions.hmi.widgets.audi.evo.widgets.LabelController;
import de.esolutions.hmi.widgets.audi.evo.widgets.PartialPopupController;
import de.esolutions.hmi.widgets.audi.evo.widgets.PartialPopupGlassplateController;
import de.esolutions.hmi.widgets.audi.evo.widgets.PartialPopupStub;
import de.esolutions.hmi.widgets.audi.evo.widgets.TitleBarWidget;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.InfoLineRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.InfolineController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.InfolineTimerController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuLayout;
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
    /* 1009 reserved (formerly cursor_magnet). */
    private static final int KEY_WIRELESS_CARPLAY = 1010;
    private static final int KEY_USB_CARPLAY      = 1011;
    private static final int KEY_CONSOLE_KEYS     = 1013;
    private static final int KEY_TOUCHPAD_MODE    = 1014;
    private static final int KEY_WIFI_INTERNET    = 1015;
    private static final int KEY_CURSOR_SPEED     = 1016;
    /* 1017 belongs to CarPlayAudioFocusPolicy (same namespace). */
    private static final int KEY_RADIO_KEY        = 1018;
    /* 1013 and 1018 are the two switches the per-key actions replaced; they are only read,
     * for a key whose action was never set.  1019..1024: action + 1 of MENU, BACK, NAV, MEDIA,
     * TEL, RADIO (ConsoleKeyCarPlay.KEY_*), 0 = never set. */
    private static final int KEY_KEY_ACTION_BASE  = 1019;
    private static final int KEY_KEY_HOLD         = 1025;
    private static final int KEY_RGI_FAR_TIMING   = 1026;
    /* 1027 reserved (formerly KEY_AUDIO_FORMAT); 1028..1034 and 1036..1042 belong to SoundProcessingProfiles. */
    private static final int KEY_DEST_SHARING     = 1035;
    private static final int KEY_ALT_MAP_VIEW     = 1043;
    private static final int KEY_ALT_SCALE        = 1044;
    /* 1045..1046 belong to SoundProcessingProfiles (CP51_CM / CP512_CM). */
    private static final int KEY_WIRED_REMINDER_ONLY   = 1047;
    private static final int KEY_CURSOR_PHYSICAL_CLICK = 1048;
    private static final int KEY_CURSOR_DOUBLE_TAP     = 1049;
    /* 1050 reserved (formerly KEY_TOUCHPAD_TYPE; touchpad geometry is auto-detected via KbdService). */
    /* 1051..1053 are taken by open pull request #255; 1054 by #288. */
    private static final int KEY_ALT_SPEED_LIMIT  = 1055;
    private static final int KEY_ALT_TRAFFIC      = 1056;

    /* Return-to-Sound navigation when CarPlay settings was opened from Sound (HMIToneEvoHigh). */
    private static final int EVENT_HK_RETURN = 1741; // SMEventSystem.HK_RETURN (verified US MU1316 + CN MU1003)
    private static final long TONE_ENTRY_WINDOW_MS = 5000L;
    private static final long SKIP_CM_MAIN_WINDOW_MS = 1000L;
    private static volatile long enteredFromToneAtMs;
    private static volatile boolean returnToToneArmed;
    private static volatile long skipCmMainUntilMs;

    /** Called by SoundControlUi when the user clicks "CarPlay settings" inside Sound. */
    public static void markEnteredFromTone() {
        enteredFromToneAtMs = System.currentTimeMillis();
        returnToToneArmed = false;
        skipCmMainUntilMs = 0L;
    }

    public static final int LEVEL_OFF = 0;
    public static final int LEVEL_NORMAL = 1;
    public static final int LEVEL_INTENSE = 2;
    private static final int UPMIX_DEFAULT = LEVEL_INTENSE, COUNT = 3;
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

    /* Apple Maps cluster camera style (#148):
     * 0 = Complementary (advertise showsInstruments: one screen detailed, other overview; default)
     * 1 = Synchronized  (omit showsInstruments: both MMI and cluster share the same detailed style) */
    public static final int ALT_MAP_VIEW_COMPLEMENTARY = 0;
    public static final int ALT_MAP_VIEW_SYNCHRONIZED  = 1;
    public static final int ALT_MAP_VIEW_DEFAULT       = ALT_MAP_VIEW_COMPLEMENTARY;

    /* Cluster render scale (#190):
     * 0 = Standard (1440x542 native, 1:1)
     * 1 = Medium   (1792x672, 1.24x, 128x32 aligned, downscaled with 8-tap RGSS+CAS)
     * 2 = Compact  (1920x720, 1.33x, MIB3-native, downscaled with 8-tap RGSS+CAS) */
    public static final int ALT_SCALE_STANDARD = 0;
    public static final int ALT_SCALE_BALANCED = 1;
    public static final int ALT_SCALE_COMPACT  = 2;
    public static final int ALT_SCALE_DEFAULT  = ALT_SCALE_STANDARD;

    /* Apple Maps speed-limit sign on the cluster map (#196), the showSpeedLimit= value of the
     * cluster URL (docs/cluster-and-rgi/CARPLAY_SPEED_LIMIT.md):
     * 0 = Off           (showSpeedLimit=no, the behaviour before this setting; default)
     * 1 = On            (showSpeedLimit=yes)
     * 2 = Follow iPhone (showSpeedLimit=user: the iPhone's own Maps speed-limit preference) */
    public static final int ALT_SPEED_LIMIT_OFF     = 0;
    public static final int ALT_SPEED_LIMIT_ON      = 1;
    public static final int ALT_SPEED_LIMIT_USER    = 2;
    public static final int ALT_SPEED_LIMIT_DEFAULT = ALT_SPEED_LIMIT_OFF;

    /* Experimental live-traffic request on the cluster map (#218). On appends a guessed
     * key, showTraffic=yes, to the cluster URL. No such key is known: DashBoard ignores
     * keys it does not parse, so On should leave the map as it is and most likely changes nothing
     * (not yet confirmed in a car).
     * 0 = Off (default, URL unchanged), 1 = On. */
    public static final int ALT_TRAFFIC_OFF     = 0;
    public static final int ALT_TRAFFIC_ON      = 1;
    public static final int ALT_TRAFFIC_DEFAULT = ALT_TRAFFIC_OFF;

    public static final int RGI_ENABLED_OFF = 0;
    public static final int RGI_ENABLED_ON = 1;
    public static final int RGI_ENABLED_DEFAULT = RGI_ENABLED_ON;

    public static final int RGI_FAR_NEXT = 0;
    public static final int RGI_FAR_STRAIGHT = 1;
    public static final int RGI_FAR_HIDDEN = 2;
    public static final int RGI_FAR_DEFAULT = RGI_FAR_NEXT;

    public static final int RGI_FAR_TIMING_EARLY = 0;
    public static final int RGI_FAR_TIMING_MEDIUM = 1;
    public static final int RGI_FAR_TIMING_LATE = 2;
    public static final int RGI_FAR_TIMING_DEFAULT = RGI_FAR_TIMING_MEDIUM;

    public static final int DEST_SHARING_AUDI_NAV = 0;
    public static final int DEST_SHARING_STAY_CARPLAY = 1;
    public static final int DEST_SHARING_DEFAULT = DEST_SHARING_AUDI_NAV;

    public static final int WIRELESS_CARPLAY_DEFAULT    = 1;
    public static final int USB_CARPLAY_DEFAULT         = 1;
    public static final int WIFI_INTERNET_DEFAULT       = 0;
    public static final int WIRED_REMINDER_ONLY_DEFAULT = 1;

    /* Hold a mapped key for its car function: 0 = off (the action fires on the press), 1 = on. */
    public static final int KEY_HOLD_DEFAULT = 1;

    public static final int TOUCHPAD_MODE_CURSOR = 0;   // free cursor, knob press clicks
    public static final int TOUCHPAD_MODE_DPAD = 1;     // swipe = focus movement (TouchpadController)
    public static final int TOUCHPAD_MODE_DEFAULT = TOUCHPAD_MODE_CURSOR;

    /* Cursor pointer speed presets (linear 1:1 gain on 45 mm / 1024 u B9 pad). */
    public static final int CURSOR_SPEED_VERY_SLOW = 0;  // 0.36 (~8.2 px/mm)
    public static final int CURSOR_SPEED_SLOW      = 1;  // 0.54 (~12.3 px/mm)
    public static final int CURSOR_SPEED_NORMAL    = 2;  // 0.72 (~16.4 px/mm)
    public static final int CURSOR_SPEED_FAST      = 3;  // 0.96 (~21.9 px/mm)
    public static final int CURSOR_SPEED_DEFAULT   = CURSOR_SPEED_NORMAL;
    private static final double[] CURSOR_SPEED_GAINS = new double[]{0.36, 0.54, 0.72, 0.96};

    /* Touchpad cursor click modes (#227): Physical Click default ON, Double-Tap to Click default OFF. */
    public static final int CURSOR_PHYSICAL_CLICK_DEFAULT = 1;
    public static final int CURSOR_DOUBLE_TAP_DEFAULT     = 0;

    /** Settings snapshot push server port (CarPlaySettingsServer, 127.0.0.1:19811). */
    public static final int SETTINGS_PORT = CarPlaySettingsServer.PORT;
    private static volatile int currentHfpActive = 0;
    private static volatile int currentStandby = 0;

    public static final int MODEL_SPATIAL          = 2500500;     // module 25, index 500
    public static final int MODEL_UPMIX            = 2500501;     // module 25, index 501
    public static final int MODEL_ALTSCREEN        = 2500502;     // module 25, index 502
    public static final int MODEL_ALT_URL          = 2500503;     // module 25, index 503
    public static final int MODEL_ALT_LAYOUT       = 2500504;     // module 25, index 504
    public static final int MODEL_RGI_ENABLED      = 2500505;     // module 25, index 505
    public static final int MODEL_RGI_FAR          = 2500506;     // module 25, index 506
    /* 2500507 reserved (formerly cursor_magnet). */
    public static final int MODEL_WIRELESS_CARPLAY = 2500508;     // module 25, index 508
    public static final int MODEL_USB_CARPLAY      = 2500509;     // module 25, index 509
    /* 2500511 reserved (formerly console_keys). */
    public static final int MODEL_TOUCHPAD_MODE    = 2500512;     // module 25, index 512
    public static final int MODEL_WIFI_INTERNET    = 2500513;     // module 25, index 513
    public static final int MODEL_CURSOR_SPEED     = 2500514;     // module 25, index 514
    /* 2500515 reserved (formerly radio_key).  516..521: one combo per console key, in
     * ConsoleKeyCarPlay.KEY_* order (MENU, BACK, NAV, MEDIA, TEL, RADIO). */
    public static final int MODEL_KEY_ACTION_BASE  = 2500516;     // module 25, index 516..521
    public static final int MODEL_KEY_HOLD         = 2500522;     // module 25, index 522
    public static final int MODEL_RGI_FAR_TIMING   = 2500523;     // module 25, index 523
    public static final int MODEL_DEST_SHARING     = 2500524;     // module 25, index 524
    public static final int MODEL_ALT_MAP_VIEW        = 2500525;     // module 25, index 525
    public static final int MODEL_ALT_SCALE           = 2500526;     // module 25, index 526
    public static final int MODEL_WIRED_REMINDER_ONLY   = 2500527;     // module 25, index 527
    public static final int MODEL_CURSOR_PHYSICAL_CLICK = 2500528;     // module 25, index 528
    public static final int MODEL_CURSOR_DOUBLE_TAP     = 2500529;     // module 25, index 529
    public static final int MODEL_ALT_SPEED_LIMIT       = 2500535;     // module 25, index 535 (530..534: open PRs)
    public static final int MODEL_ALT_TRAFFIC           = 2500536;     // module 25, index 536
    /* 2500530 reserved (formerly MODEL_TOUCHPAD_TYPE). */

    private static final int INDEX_SPATIAL          = MODEL_SPATIAL % 100000;
    private static final int INDEX_UPMIX            = MODEL_UPMIX % 100000;
    private static final int INDEX_ALTSCREEN        = MODEL_ALTSCREEN % 100000;
    private static final int INDEX_ALT_URL          = MODEL_ALT_URL % 100000;
    private static final int INDEX_ALT_LAYOUT       = MODEL_ALT_LAYOUT % 100000;
    private static final int INDEX_RGI_ENABLED      = MODEL_RGI_ENABLED % 100000;
    private static final int INDEX_RGI_FAR          = MODEL_RGI_FAR % 100000;
    private static final int INDEX_WIRELESS_CARPLAY = MODEL_WIRELESS_CARPLAY % 100000;
    private static final int INDEX_USB_CARPLAY      = MODEL_USB_CARPLAY % 100000;
    private static final int INDEX_TOUCHPAD_MODE    = MODEL_TOUCHPAD_MODE % 100000;
    private static final int INDEX_WIFI_INTERNET    = MODEL_WIFI_INTERNET % 100000;
    private static final int INDEX_CURSOR_SPEED     = MODEL_CURSOR_SPEED % 100000;
    private static final int INDEX_KEY_ACTION_BASE  = MODEL_KEY_ACTION_BASE % 100000;
    private static final int INDEX_KEY_HOLD         = MODEL_KEY_HOLD % 100000;
    private static final int INDEX_RGI_FAR_TIMING   = MODEL_RGI_FAR_TIMING % 100000;
    private static final int INDEX_DEST_SHARING     = MODEL_DEST_SHARING % 100000;
    private static final int INDEX_ALT_MAP_VIEW        = MODEL_ALT_MAP_VIEW % 100000;
    private static final int INDEX_ALT_SCALE           = MODEL_ALT_SCALE % 100000;
    private static final int INDEX_WIRED_REMINDER_ONLY   = MODEL_WIRED_REMINDER_ONLY % 100000;
    private static final int INDEX_CURSOR_PHYSICAL_CLICK = MODEL_CURSOR_PHYSICAL_CLICK % 100000;
    private static final int INDEX_CURSOR_DOUBLE_TAP     = MODEL_CURSOR_DOUBLE_TAP % 100000;
    private static final int INDEX_ALT_SPEED_LIMIT       = MODEL_ALT_SPEED_LIMIT % 100000;
    private static final int INDEX_ALT_TRAFFIC           = MODEL_ALT_TRAFFIC % 100000;

    /* Stock ConnectivityModelBank WLAN switches (identical across US/EU/CN jars).
     * Not added to EXTRA_MODELS — already registered in ConnectivityModelBank.modelIDs. */
    public static final int MODEL_WLAN_MODE         = 2500229; // WlanMode.wlanModeChoice (0=off, 1=on)
    public static final int MODEL_WLAN_VISIBILITY   = 2500020; // AbstractHotSpotProfile.visibilityChoice (0=hidden, 1=visible)
    private static final int INDEX_WLAN_MODE        = MODEL_WLAN_MODE % 100000;
    private static final int INDEX_WLAN_VISIBILITY  = MODEL_WLAN_VISIBILITY % 100000;

    /* Custom unbound partial popups (module 25 -> ConnectivityScreenFactory). */
    public static final int POPUP_WLAN_OFF_LOCKED        = 2509980;
    public static final int POPUP_WLAN_VIS_LOCKED        = 2509981;
    public static final int POPUP_WLAN_SSID_HIDDEN_WARN  = 2509982;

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
    private static final int INTERNAL_ID_WIRELESS_CARPLAY = 2509918;
    private static final int INTERNAL_ID_USB_CARPLAY      = 2509919;
    private static final int INTERNAL_ID_TOUCHPAD_MODE    = 2509922;
    private static final int INTERNAL_ID_WIFI_INTERNET    = 2509923;
    private static final int INTERNAL_ID_CURSOR_SPEED     = 2509924;
    private static final int INTERNAL_ID_KEY_ACTION_BASE  = 2509940;   // ..2509945
    private static final int INTERNAL_ID_KEY_HOLD         = 2509946;
    private static final int INTERNAL_ID_RGI_FAR_TIMING   = 2509947;
    private static final int INTERNAL_ID_FAV_BUTTONS      = 2509948;
    private static final int INTERNAL_ID_DEST_SHARING     = 2509949;
    private static final int INTERNAL_ID_ALT_MAP_VIEW        = 2509950;
    private static final int INTERNAL_ID_ALT_SCALE           = 2509951;
    private static final int INTERNAL_ID_WIRED_REMINDER_ONLY   = 2509952;
    private static final int INTERNAL_ID_CURSOR_PHYSICAL_CLICK = 2509953;
    private static final int INTERNAL_ID_CURSOR_DOUBLE_TAP     = 2509954;
    /* 2509955..2509959 are taken by open pull requests (#198, #255, #288); 2509960/61,
     * 2509965 and 2509970.. by AppLinksSettingsMenu, which shares this MenuController;
     * 2509962 by open pull request #233. */
    private static final int INTERNAL_ID_ALT_SPEED_LIMIT       = 2509963;
    private static final int INTERNAL_ID_ALT_TRAFFIC           = 2509964;
    /* 2509955 reserved (formerly INTERNAL_ID_TOUCHPAD_TYPE). */
    private static final int INTERNAL_ID_SEC_CONNECTION   = 2509930;
    private static final int INTERNAL_ID_SEC_AUDIO        = 2509931;
    private static final int INTERNAL_ID_SEC_CLUSTER      = 2509932;
    /* 2509933 reserved (formerly Controls header, split into Touchpad + Buttons). */
    private static final int INTERNAL_ID_SEC_TOUCHPAD     = 2509934;
    private static final int INTERNAL_ID_SEC_BUTTONS      = 2509935;

    // HMIConnectivityEvoHigh string table slots 1500..1609 (text ids 2501500..2501609)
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
    public static final int TEXT_WIRELESS_CARPLAY       = 2501525;
    public static final int TEXT_WIRELESS_CARPLAY_HINT  = 2501526;
    public static final int TEXT_USB_CARPLAY            = 2501527;
    public static final int TEXT_USB_CARPLAY_HINT       = 2501528;
    public static final int TEXT_KEY_MENU               = 2501529;
    public static final int TEXT_KEY_HINT               = 2501530;
    public static final int TEXT_TOUCHPAD_MODE          = 2501531;
    public static final int TEXT_TOUCHPAD_MODE_CURSOR   = 2501532;
    public static final int TEXT_TOUCHPAD_MODE_DPAD     = 2501533;
    public static final int TEXT_TOUCHPAD_MODE_HINT     = 2501534;
    public static final int TEXT_SECTION_CONNECTION     = 2501535;
    public static final int TEXT_SECTION_AUDIO          = 2501536;
    public static final int TEXT_SECTION_CLUSTER        = 2501537;
    public static final int TEXT_SECTION_CONTROLS       = 2501538;
    public static final int TEXT_WIFI_INTERNET          = 2501539;
    public static final int TEXT_WIFI_INTERNET_HINT     = 2501540;
    public static final int TEXT_CURSOR_SPEED           = 2501541;
    public static final int TEXT_CURSOR_SPEED_VERY_SLOW = 2501542;
    public static final int TEXT_CURSOR_SPEED_SLOW      = 2501543;
    public static final int TEXT_CURSOR_SPEED_NORMAL    = 2501544;
    public static final int TEXT_CURSOR_SPEED_FAST      = 2501545;
    public static final int TEXT_CURSOR_SPEED_HINT      = 2501546;
    public static final int TEXT_KEY_HOLD               = 2501547;
    public static final int TEXT_KEY_HOLD_HINT          = 2501548;
    public static final int TEXT_KEY_BACK               = 2501549;
    public static final int TEXT_KEY_NAV                = 2501550;
    public static final int TEXT_KEY_MEDIA              = 2501551;
    public static final int TEXT_KEY_TEL                = 2501552;
    public static final int TEXT_KEY_RADIO              = 2501553;
    public static final int TEXT_KEY_BACK_HINT          = 2501554;
    public static final int TEXT_KEY_ACTION_HOME        = 2501555;
    public static final int TEXT_KEY_ACTION_MAPS        = 2501556;
    public static final int TEXT_KEY_ACTION_MEDIA       = 2501557;
    public static final int TEXT_KEY_ACTION_NOWPLAYING  = 2501558;
    public static final int TEXT_KEY_ACTION_PHONE       = 2501559;
    public static final int TEXT_RGI_FAR_TIMING         = 2501560;
    public static final int TEXT_RGI_FAR_TIMING_EARLY   = 2501561;
    public static final int TEXT_RGI_FAR_TIMING_MEDIUM  = 2501562;
    public static final int TEXT_RGI_FAR_TIMING_LATE    = 2501563;
    public static final int TEXT_RGI_FAR_TIMING_HINT    = 2501564;
    public static final int TEXT_FAV_BUTTONS                  = 2501565;
    public static final int TEXT_FAV_BUTTONS_HINT             = 2501566;
    public static final int TEXT_SPATIAL_HINT_512             = 2501567;
    public static final int TEXT_UPMIX_HINT_512               = 2501568;
    public static final int TEXT_FAV_REFRESH                  = 2501569;
    public static final int TEXT_FAV_REFRESH_HINT             = 2501570;
    public static final int TEXT_FAV_REFRESH_DISABLED_HINT    = 2501571;
    public static final int TEXT_FAV_SWITCH_PHONE_HINT        = 2501572;
    public static final int TEXT_FAV_APPS_HEADER              = 2501573;
    public static final int TEXT_FAV_HOLD_HINT                = 2501574;
    public static final int TEXT_FAV_EMPTY                    = 2501575;
    public static final int TEXT_FAV_EMPTY_DISCONNECTED_HINT  = 2501576;
    public static final int TEXT_FAV_EMPTY_ENHANCED_HINT      = 2501577;
    public static final int TEXT_FAV_EMPTY_REFRESH_HINT       = 2501578;
    public static final int TEXT_DEST_SHARING                 = 2501579;
    public static final int TEXT_DEST_SHARING_AUDI_NAV        = 2501580;
    public static final int TEXT_DEST_SHARING_CARPLAY         = 2501581;
    public static final int TEXT_DEST_SHARING_HINT            = 2501582;
    public static final int TEXT_WLAN_OFF_LOCKED_POPUP        = 2501583;
    public static final int TEXT_WLAN_VIS_LOCKED_POPUP        = 2501584;
    public static final int TEXT_ALT_MAP_VIEW                 = 2501585;
    public static final int TEXT_ALT_MAP_VIEW_COMPLEMENTARY   = 2501586;
    public static final int TEXT_ALT_MAP_VIEW_SYNCHRONIZED    = 2501587;
    public static final int TEXT_ALT_MAP_VIEW_HINT            = 2501588;
    public static final int TEXT_SECTION_TOUCHPAD             = 2501589;
    public static final int TEXT_SECTION_BUTTONS              = 2501590;
    public static final int TEXT_ALT_SCALE                    = 2501591;
    public static final int TEXT_ALT_SCALE_STANDARD           = 2501592;
    public static final int TEXT_ALT_SCALE_BALANCED           = 2501593;
    public static final int TEXT_ALT_SCALE_COMPACT            = 2501594;
    public static final int TEXT_ALT_SCALE_HINT               = 2501595;
    public static final int TEXT_WIRED_REMINDER_ONLY          = 2501596;
    public static final int TEXT_WIRED_REMINDER_ONLY_HINT     = 2501597;
    public static final int TEXT_CURSOR_PHYSICAL_CLICK        = 2501598;
    public static final int TEXT_CURSOR_PHYSICAL_CLICK_HINT   = 2501599;
    public static final int TEXT_CURSOR_DOUBLE_TAP            = 2501600;
    public static final int TEXT_CURSOR_DOUBLE_TAP_HINT       = 2501601;
    public static final int TEXT_WIRELESS_SSID_HIDDEN_WARN    = 2501602;
    public static final int TEXT_WLAN_SSID_HIDDEN_POPUP       = 2501603;
    public static final int TEXT_SPEED_LIMIT                  = 2501604;
    public static final int TEXT_SPEED_LIMIT_ON               = 2501605;
    public static final int TEXT_SPEED_LIMIT_USER             = 2501606;
    public static final int TEXT_SPEED_LIMIT_HINT             = 2501607;
    public static final int TEXT_TRAFFIC                      = 2501608;
    public static final int TEXT_TRAFFIC_HINT                 = 2501609;
    private static final int TEXT_LAST                        = TEXT_TRAFFIC_HINT;

    /* Rows and choices in ConsoleKeyCarPlay.KEY_* / ACTION_* order; Off shares the UpMix text. */
    private static final int[] KEY_LABEL_TEXTS = new int[]{
        TEXT_KEY_MENU, TEXT_KEY_BACK, TEXT_KEY_NAV, TEXT_KEY_MEDIA, TEXT_KEY_TEL, TEXT_KEY_RADIO };
    private static final int[] KEY_ACTION_TEXTS = new int[]{
        TEXT_UPMIX_OFF, TEXT_KEY_ACTION_HOME, TEXT_KEY_ACTION_MAPS, TEXT_KEY_ACTION_MEDIA,
        TEXT_KEY_ACTION_NOWPLAYING, TEXT_KEY_ACTION_PHONE };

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
        "Choose where turn cards and ETA appear on the map",
        "Route Guidance",
        "Show turns in the instrument cluster and Head-Up Display",
        "Map Cards during Guidance",
        "Hidden",
        "Shown",
        "Hide CarPlay turn cards during Route Guidance",
        "Guidance Maneuver Preview",
        "Always next maneuver",
        "Follow road when far",
        "Show next turn, straight arrow, or nothing until near",
        "Wireless CarPlay",
        "Allow wireless CarPlay (first connected phone stays active)",
        "USB CarPlay",
        "Allow CarPlay via USB (Off = charging only)",
        "MENU Key",
        "Short press while CarPlay is connected (Off = car function)",
        "Touchpad Mode",
        "Cursor",
        "D-pad",
        "Press the knob to click with cursor, or swipe to navigate",
        "Connection",
        "Audio",
        "Cluster & Navigation",
        "Controls",
        "Car Wi-Fi Internet",
        "Use the car SIM internet via CarPlay Wi-Fi; waits for SIM on cold boot (Off = iPhone cellular)",
        "Cursor Speed",
        "Very Slow",
        "Slow",
        "Normal",
        "Fast",
        "Adjust touchpad cursor speed",
        "Hold Key for Car Function",
        "Hold a key mapped to CarPlay to use its car function",
        "BACK Key",
        "NAV Key",
        "MEDIA Key",
        "TEL Key",
        "RADIO Key",
        "Short press on the CarPlay screen (Off = CarPlay Back)",
        "CarPlay Home",
        "Maps",
        "Media App",
        "Now Playing",
        "Phone",
        "Preview Timing",
        "Early",
        "Medium",
        "Late",
        "When turns appear in Follow road or Hidden mode",
        "Assign App to Favorite",
        "Highlight a CarPlay app and hold favorite button 1-8",
        "Play Dolby Atmos 5.1.2 and 5.1 in supported apps",
        "Expand stereo audio into multichannel surround sound",
        "Refresh app list",
        "Reload CarPlay apps and icons from iPhone",
        "Connect an iPhone via CarPlay to refresh apps",
        "Switch cached iPhone app list",
        "CarPlay apps",
        "Press and hold favorite button 1-8 to assign",
        "No CarPlay apps available",
        "Connect an iPhone via CarPlay to load its app list",
        "Enable Enhanced Integration on iPhone (Forget & re-pair)",
        "Select Refresh app list above to reload apps",
        "Apple Maps Destination",
        "Switch to Audi Nav",
        "Stay in CarPlay",
        "Action after accepting a shared Apple Maps destination",
        "Wi-Fi must stay on for Wireless CarPlay. Turn off Wireless CarPlay in CarPlay settings first.",
        "Wi-Fi hotspot must stay visible for Wireless CarPlay. Turn off Wireless CarPlay in CarPlay settings first.",
        "Apple Maps View",
        "Complementary",
        "Synchronized",
        "Overview on one screen or detail on both (next reconnect)",
        "Touchpad",
        "Buttons",
        "Cluster Scale",
        "Standard (1440x542)",
        "Medium (1792x672)",
        "Compact (1920x720)",
        "Show more of the map in the cluster (next reconnect)",
        "Wired Phone Reminder Only",
        "Skip reminder for wireless CarPlay (USB & Phone Box stay on)",
        "Physical Click",
        "Press the knob or touchpad to click under the cursor",
        "Double-Tap to Click",
        "Double-tap the touchpad to click under the cursor",
        "Wi-Fi SSID is hidden - enable visibility in MMI Wi-Fi settings",
        "Wi-Fi hotspot SSID is hidden. Enable visibility in MMI Wi-Fi settings for Wireless CarPlay.",
        "Speed Limit Sign",
        "On",
        "Follow iPhone",
        "Show the Apple Maps speed limit on the cockpit map",
        "Traffic (experimental)",
        "Test: ask the map app for live traffic on the cockpit map"
    };

    private static final int[] SUBMENU_BITMAPS = new int[]{39, 39, 39, 39};
    private static final int[] COMBO_BITMAPS = createComboBitmaps();

    private static volatile IFrameworkAccess fw;
    private static volatile IFrameworkAccess lastFactoryFw;
    private static volatile Factory lastFactory;
    private static volatile boolean wirelessCarPlayLoaded = false;
    private static volatile int amplifier = -1;
    private static volatile ChoiceModel spatialModel;
    private static volatile ChoiceModel upmixModel;
    private static volatile ChoiceModel altScreenModel;
    private static volatile ChoiceModel altUrlModel;
    private static volatile ChoiceModel altLayoutModel;
    private static volatile ChoiceModel altMapViewModel;
    private static volatile ChoiceModel altScaleModel;
    private static volatile ChoiceModel altSpeedLimitModel;
    private static volatile ChoiceModel altTrafficModel;
    private static volatile ChoiceModel rgiEnabledModel;
    private static volatile ChoiceModel rgiFarModel;
    private static volatile ChoiceModel rgiFarTimingModel;
    private static volatile ChoiceModel destSharingModel;
    private static volatile ChoiceModel wirelessCarPlayModel;
    private static volatile ChoiceModel usbCarPlayModel;
    private static volatile ChoiceModel touchpadModeModel;
    private static volatile ChoiceModel wifiInternetModel;
    private static volatile ChoiceModel wiredReminderOnlyModel;
    private static volatile ChoiceModel cursorSpeedModel;
    private static volatile ChoiceModel cursorPhysicalClickModel;
    private static volatile ChoiceModel cursorDoubleTapModel;
    private static final ChoiceModel[] keyActionModels = new ChoiceModel[ConsoleKeyCarPlay.KEY_COUNT];
    private static volatile ChoiceModel keyHoldModel;

    private static volatile MenuItemController spatialMenuItem;
    private static volatile MenuItemController upmixMenuItem;
    private static volatile MenuItemController altLayoutMenuItem;
    private static volatile MenuItemController altMapViewMenuItem;
    private static volatile MenuItemController altScaleMenuItem;
    private static volatile MenuItemController altSpeedLimitMenuItem;
    private static volatile MenuItemController altTrafficMenuItem;
    private static volatile MenuItemController altUrlMenuItem;
    private static volatile MenuItemController rgiFarMenuItem;
    private static volatile MenuItemController rgiFarTimingMenuItem;
    private static volatile MenuItemController wirelessCarPlayMenuItem;
    private static volatile MenuItemController wifiInternetMenuItem;
    private static volatile MenuItemController cursorSpeedMenuItem;
    private static volatile MenuItemController cursorPhysicalClickMenuItem;
    private static volatile MenuItemController cursorDoubleTapMenuItem;
    private static volatile MenuItemController keyHoldMenuItem;

    private static volatile int pendingSpatial         = SPATIAL_DEFAULT;
    private static volatile int pendingUpmixChoice     = CHOICE_INTENSE;
    private static volatile int pendingAltScreen       = ALTSCREEN_DEFAULT;
    private static volatile int pendingAltUrl          = ALT_URL_DEFAULT;
    private static volatile int pendingAltLayout       = ALT_LAYOUT_DEFAULT;
    private static volatile int pendingAltMapView      = ALT_MAP_VIEW_DEFAULT;
    private static volatile int pendingAltScale        = ALT_SCALE_DEFAULT;
    private static volatile int pendingAltSpeedLimit   = ALT_SPEED_LIMIT_DEFAULT;
    private static volatile int pendingAltTraffic      = ALT_TRAFFIC_DEFAULT;
    private static volatile int pendingRgiEnabled      = RGI_ENABLED_DEFAULT;
    private static volatile int pendingRgiFar          = RGI_FAR_DEFAULT;
    private static volatile int pendingRgiFarTiming    = RGI_FAR_TIMING_DEFAULT;
    private static volatile int pendingDestSharing     = DEST_SHARING_DEFAULT;
    private static volatile int pendingWirelessCarPlay = WIRELESS_CARPLAY_DEFAULT;
    private static volatile int pendingUsbCarPlay      = USB_CARPLAY_DEFAULT;
    private static volatile int pendingTouchpadMode    = TOUCHPAD_MODE_DEFAULT;
    private static volatile int pendingWifiInternet       = WIFI_INTERNET_DEFAULT;
    private static volatile int pendingWiredReminderOnly  = WIRED_REMINDER_ONLY_DEFAULT;
    private static volatile int pendingCursorSpeed        = CURSOR_SPEED_DEFAULT;
    private static volatile int pendingCursorPhysicalClick = CURSOR_PHYSICAL_CLICK_DEFAULT;
    private static volatile int pendingCursorDoubleTap     = CURSOR_DOUBLE_TAP_DEFAULT;
    private static volatile int pendingKeyHold            = KEY_HOLD_DEFAULT;

    private static volatile int currentSpatial            = SPATIAL_DEFAULT;
    private static volatile int currentLevel              = LEVEL_INTENSE;
    private static volatile int currentAltScreen          = ALTSCREEN_DEFAULT;
    private static volatile int currentAltUrl             = ALT_URL_DEFAULT;
    private static volatile int currentAltLayout          = ALT_LAYOUT_DEFAULT;
    private static volatile int currentAltMapView         = ALT_MAP_VIEW_DEFAULT;
    private static volatile int currentAltScale           = ALT_SCALE_DEFAULT;
    private static volatile int currentAltSpeedLimit      = ALT_SPEED_LIMIT_DEFAULT;
    private static volatile int currentAltTraffic         = ALT_TRAFFIC_DEFAULT;
    private static volatile int currentRgiEnabled         = RGI_ENABLED_DEFAULT;
    private static volatile int currentRgiFar             = RGI_FAR_DEFAULT;
    private static volatile int currentRgiFarTiming       = RGI_FAR_TIMING_DEFAULT;
    private static volatile int currentDestSharing        = DEST_SHARING_DEFAULT;
    private static volatile int currentWirelessCarPlay    = WIRELESS_CARPLAY_DEFAULT;
    private static volatile int currentUsbCarPlay         = USB_CARPLAY_DEFAULT;
    private static volatile int currentTouchpadMode       = TOUCHPAD_MODE_DEFAULT;
    private static volatile int currentWifiInternet       = WIFI_INTERNET_DEFAULT;
    private static volatile int currentWiredReminderOnly  = WIRED_REMINDER_ONLY_DEFAULT;
    private static volatile int currentCursorSpeed        = CURSOR_SPEED_DEFAULT;
    private static volatile int currentCursorPhysicalClick = CURSOR_PHYSICAL_CLICK_DEFAULT;
    private static volatile int currentCursorDoubleTap     = CURSOR_DOUBLE_TAP_DEFAULT;
    private static volatile int currentKeyHold         = KEY_HOLD_DEFAULT;
    /* Replaced as a whole on every change, so readers never see a half-written set. */
    private static volatile int[] currentKeyActions    = defaultKeyActions(true, false);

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

    /** The shared runtime env file the installer writes; its AUDIO_AMP_MODE line drives the
     *  hook's hardware policy (hook/audio/audio_hook.c, spa_audio_config_init_once). */
    public static final String ENV_FILE = "/mnt/app/root/hooks/carplay.env";
    /** -1 = not read yet, 0 = the hook bypasses all sample processing, 1 = it processes. */
    private static volatile int hookPolicy = -1;
    /** -1 = not read yet, 0 = standard/5.1 amp, 1 = patched 5.1.2 external amp. */
    private static volatile int amp512Policy = -1;

    public static IFrameworkAccess getFramework() {
        return fw;
    }

    public static int currentLevel() {
        return currentLevel;
    }

    public static boolean isAmp512() {
        int p = amp512Policy;
        if (p < 0) {
            p = readAmp512Policy(ENV_FILE) ? 1 : 0;
            amp512Policy = p;
        }
        return p == 1;
    }

    public static void setAmp512ForTest(boolean enabled) {
        amp512Policy = enabled ? 1 : 0;
    }

    public static void resetAmp512ForTest() {
        amp512Policy = -1;
    }

    private static String readAudioAmpMode(String path) {
        return readEnvValue(path, "AUDIO_AMP_MODE");
    }

    private static String readEnvFile(String path) throws java.io.IOException {
        FileInputStream in = null;
        try {
            in = new FileInputStream(path);
            byte[] buf = new byte[65536];
            int n = 0, r;
            while (n < buf.length && (r = in.read(buf, n, buf.length - n)) > 0) n += r;
            return new String(buf, 0, n, "ISO-8859-1");
        } finally {
            try { if (in != null) in.close(); } catch (Throwable t) { /* nothing to do */ }
        }
    }

    private static String parseEnvValue(String text, String key) {
        String modeKey = "export " + key + "=";
        int at = text.startsWith(modeKey) ? 0 : text.indexOf("\n" + modeKey);
        if (at < 0) return null;
        int start = text.indexOf('=', at) + 1;
        int end = start;
        while (end < text.length()) {
            char c = text.charAt(end);
            if (c == '\n' || c == '\r' || c == ' ' || c == '\t') break;
            end++;
        }
        return text.substring(start, end);
    }

    /** Read the value of a single `export KEY=VALUE` line from carplay.env (or null if absent). */
    public static String readEnvValue(String path, String key) {
        if (path == null || key == null || key.length() == 0) return null;
        try {
            return parseEnvValue(readEnvFile(path), key);
        } catch (Throwable t) {
            return null;
        }
    }

    public static boolean readAmp512Policy(String path) {
        return "external_512".equals(readAudioAmpMode(path));
    }

    public static boolean isSpatialEnabled() {
        return currentSpatial != SPATIAL_OFF;
    }

    private static boolean hookProcessesAudio() {
        int policy = hookPolicy;
        if (policy < 0) {
            policy = readHookPolicy(ENV_FILE) ? 1 : 0;
            hookPolicy = policy;
            if (policy == 0) Log.w(TAG, "hook amplifier policy is bypass (" + ENV_FILE
                + "); audio controls stay disabled");
        }
        return policy == 1;
    }

    /** The hook's own reading of the hardware profile: AUDIO_AMP_MODE=external or external_512
     *  (or legacy AUDIO_EXTERNAL_AMP=1) turns processing on; anything else or missing is bypass.
     *  The runtime AmplifierListener and the installer's one-time E2P read can disagree (a slow
     *  RCC at install time leaves internal on a B&amp;O car); the hook obeys carplay.env, so the
     *  menu must too. An unreadable file proves nothing: fall back to amplifier alone. */
    public static boolean readHookPolicy(String path) {
        if (path == null) return true;
        try {
            String text = readEnvFile(path);
            String mode = parseEnvValue(text, "AUDIO_AMP_MODE");
            if (mode != null) {
                return "external".equals(mode) || "external_512".equals(mode);
            }
            String legacy = parseEnvValue(text, "AUDIO_EXTERNAL_AMP");
            return legacy != null && legacy.length() > 0 && legacy.charAt(0) == '1';
        } catch (Throwable t) {
            return true;
        }
    }

    public static boolean isWiredReminderOnly() {
        return currentWiredReminderOnly != 0;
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

    public static int getAltMapView() {
        return currentAltMapView;
    }

    public static int getAltScale() {
        return currentAltScale;
    }

    public static int getAltSpeedLimit() {
        return currentAltSpeedLimit;
    }

    public static int getAltTraffic() {
        return currentAltTraffic;
    }

    public static boolean isRgiEnabled() {
        return currentRgiEnabled == RGI_ENABLED_ON;
    }

    public static boolean isRgiFarStraight() {
        return currentRgiFar == RGI_FAR_STRAIGHT;
    }

    public static boolean isRgiFarHidden() {
        return currentRgiFar == RGI_FAR_HIDDEN;
    }

    public static int getRgiFarTiming() {
        return currentRgiFarTiming;
    }

    public static int getDestSharingMode() {
        return currentDestSharing;
    }

    public static boolean isWirelessCarPlayEnabled() {
        return currentWirelessCarPlay != 0;
    }

    public static boolean isWirelessCarPlayLoaded() {
        return wirelessCarPlayLoaded;
    }

    public static boolean isUsbCarPlayEnabled() {
        return currentUsbCarPlay != 0;
    }

    public static boolean isWifiInternetEnabled() {
        return currentWifiInternet != 0;
    }

    /** The action of a console key (ConsoleKeyCarPlay.KEY_* -> ACTION_*). */
    public static int keyAction(int key) {
        int[] actions = currentKeyActions;
        return ConsoleKeyCarPlay.validKey(key) ? actions[key] : ConsoleKeyCarPlay.ACTION_OFF;
    }

    /** True when holding a mapped key does its car function instead of the CarPlay action. */
    public static boolean isKeyHoldStock() {
        return currentKeyHold != 0;
    }

    static int[] defaultKeyActions(boolean legacyConsoleKeys, boolean legacyRadioStock) {
        int[] actions = new int[ConsoleKeyCarPlay.KEY_COUNT];
        for (int k = 0; k < actions.length; k++) {
            actions[k] = ConsoleKeyCarPlay.defaultAction(k, legacyConsoleKeys, legacyRadioStock);
        }
        return actions;
    }

    /** Stored value (action + 1, 0 = never set) to an action; unset or invalid gives the default. */
    public static int keyActionFromStored(int stored, int def) {
        int action = stored - 1;
        return (stored > 0 && ConsoleKeyCarPlay.validAction(action)) ? action : def;
    }

    /** True when the MMI touchpad should drive the cursor; false = DPAD focus movement. */
    public static boolean isTouchpadCursorMode() {
        return currentTouchpadMode == TOUCHPAD_MODE_CURSOR;
    }

    /** Selected cursor speed index (0=Very Slow, 1=Slow, 2=Normal, 3=Fast). */
    public static int getCursorSpeed() {
        return currentCursorSpeed;
    }

    /** Linear 1:1 cursor gain for the active Cursor Speed preset. */
    public static double cursorGain() {
        int idx = currentCursorSpeed;
        if (idx < 0 || idx >= CURSOR_SPEED_GAINS.length) idx = CURSOR_SPEED_DEFAULT;
        return CURSOR_SPEED_GAINS[idx];
    }

    /** True when pressing the physical knob/touchpad clicks/drags under the cursor (default ON). */
    public static boolean isCursorPhysicalClickEnabled() {
        return currentCursorPhysicalClick != 0;
    }

    /** True when double-tapping the capacitive touchpad clicks under the visible cursor (default OFF). */
    public static boolean isCursorDoubleTapEnabled() {
        return currentCursorDoubleTap != 0;
    }

    /** Send active AltScreen enable, URL policy, card placement, map view, scale mode and
     *  speed-limit sign policy and the experimental traffic request to the C hook. */
    public static boolean sendAltConfigToHook() {
        byte[] payload = new byte[]{
            (byte) currentAltScreen,
            (byte) currentAltUrl,
            (byte) currentAltLayout,
            (byte) currentAltMapView,
            (byte) currentAltScale,
            (byte) currentAltSpeedLimit,
            (byte) currentAltTraffic
        };
        return CarplayBus.getInstance().sendStickyBinary(CarplayBus.CMD_ALT_CFG, payload);
    }

    /** Push current wireless/SI settings + HFP + MMI standby state to wireless-daemon over TCP :19811. */
    public static void publishDaemonSettings() {
        String snapshot = formatDaemonSettings(
            currentWirelessCarPlay, currentUsbCarPlay, currentWifiInternet, 1, currentHfpActive,
            currentStandby);
        CarPlaySettingsServer.getInstance().publish(snapshot);
    }

    /** Called by ExternalEventsListener on native HU HFP call start/end. */
    public static void setHfpCallActive(boolean active) {
        int v = active ? 1 : 0;
        if (currentHfpActive == v) return;
        currentHfpActive = v;
        publishDaemonSettings();
    }

    /** Called by CarPlayBtProfileGuard on DSIPowerManagement standby enter/leave. While set,
     *  wireless-daemon keeps idle recovery (BT reconnect, DNS-SD, RFCOMM SI admission) paused
     *  so no dio_manager is spawned with uap0 down. Re-sent on every :19811 reconnect. */
    public static void setPowerStandby(boolean standby) {
        int v = standby ? 1 : 0;
        if (currentStandby == v) return;
        currentStandby = v;
        publishDaemonSettings();
        try { CarPlayWlanGuard.onPowerStandbyChanged(); } catch (Throwable t) { /* ignore */ }
    }

    public static boolean isPowerStandby() {
        return currentStandby != 0;
    }

    /** HMI boot (CarPlayApp.startTransport): stored settings -> sockets and UI models. Never throws. */
    public static void boot(IFrameworkAccess framework) {
        try {
            fw = framework;
            try { CarPlayPresetHandler.boot(framework); } catch (Throwable t) { Log.w(TAG, "preset boot: " + t); }
            try { com.luka.carplay.tone.SoundControlUi.setFramework(framework); } catch (Throwable ignored) { }
            try { SoundProcessingProfiles.setFramework(framework); } catch (Throwable ignored) { }
            try {
                FlushValuesDict.register(NAMESPACE, KEY_UPMIX);
                FlushValuesDict.register(NAMESPACE, KEY_SPATIAL);
                FlushValuesDict.register(NAMESPACE, KEY_ALTSCREEN);
                FlushValuesDict.register(NAMESPACE, KEY_ALT_URL);
                FlushValuesDict.register(NAMESPACE, KEY_ALT_LAYOUT);
                FlushValuesDict.register(NAMESPACE, KEY_ALT_MAP_VIEW);
                FlushValuesDict.register(NAMESPACE, KEY_ALT_SCALE);
                FlushValuesDict.register(NAMESPACE, KEY_ALT_SPEED_LIMIT);
                FlushValuesDict.register(NAMESPACE, KEY_ALT_TRAFFIC);
                FlushValuesDict.register(NAMESPACE, KEY_RGI_ENABLED);
                FlushValuesDict.register(NAMESPACE, KEY_RGI_FAR);
                FlushValuesDict.register(NAMESPACE, KEY_RGI_FAR_TIMING);
                FlushValuesDict.register(NAMESPACE, KEY_DEST_SHARING);
                FlushValuesDict.register(NAMESPACE, KEY_SOUND_PROCESSING);
                FlushValuesDict.register(NAMESPACE, KEY_WIRELESS_CARPLAY);
                FlushValuesDict.register(NAMESPACE, KEY_USB_CARPLAY);
                FlushValuesDict.register(NAMESPACE, KEY_CONSOLE_KEYS);
                FlushValuesDict.register(NAMESPACE, KEY_TOUCHPAD_MODE);
                FlushValuesDict.register(NAMESPACE, KEY_WIFI_INTERNET);
                FlushValuesDict.register(NAMESPACE, KEY_WIRED_REMINDER_ONLY);
                FlushValuesDict.register(NAMESPACE, KEY_CURSOR_SPEED);
                FlushValuesDict.register(NAMESPACE, KEY_CURSOR_PHYSICAL_CLICK);
                FlushValuesDict.register(NAMESPACE, KEY_CURSOR_DOUBLE_TAP);
                FlushValuesDict.register(NAMESPACE, KEY_RADIO_KEY);
                for (int k = 0; k < ConsoleKeyCarPlay.KEY_COUNT; k++) {
                    FlushValuesDict.register(NAMESPACE, KEY_KEY_ACTION_BASE + k);
                }
                FlushValuesDict.register(NAMESPACE, KEY_KEY_HOLD);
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
            currentAltMapView = readBounded(KEY_ALT_MAP_VIEW, ALT_MAP_VIEW_DEFAULT, 0, 1);
            currentAltScale = readBounded(KEY_ALT_SCALE, ALT_SCALE_DEFAULT, 0, ALT_SCALE_COMPACT);
            currentAltSpeedLimit = readBounded(KEY_ALT_SPEED_LIMIT, ALT_SPEED_LIMIT_DEFAULT, 0, ALT_SPEED_LIMIT_USER);
            currentAltTraffic = readBounded(KEY_ALT_TRAFFIC, ALT_TRAFFIC_DEFAULT, 0, ALT_TRAFFIC_ON);
            currentRgiEnabled = readBounded(KEY_RGI_ENABLED, RGI_ENABLED_DEFAULT, 0, 1);
            currentRgiFar = readBounded(KEY_RGI_FAR, RGI_FAR_DEFAULT, 0, 2);
            currentRgiFarTiming = readBounded(KEY_RGI_FAR_TIMING, RGI_FAR_TIMING_DEFAULT, 0, 2);
            currentDestSharing = readBounded(KEY_DEST_SHARING, DEST_SHARING_DEFAULT, 0, 1);
            currentWirelessCarPlay = readBounded(KEY_WIRELESS_CARPLAY, WIRELESS_CARPLAY_DEFAULT, 0, 1);
            wirelessCarPlayLoaded = true;
            currentUsbCarPlay = readBounded(KEY_USB_CARPLAY, USB_CARPLAY_DEFAULT, 0, 1);
            currentTouchpadMode = readBounded(KEY_TOUCHPAD_MODE, TOUCHPAD_MODE_DEFAULT, 0, 1);
            currentWifiInternet = readBounded(KEY_WIFI_INTERNET, WIFI_INTERNET_DEFAULT, 0, 1);
            currentWiredReminderOnly = readBounded(KEY_WIRED_REMINDER_ONLY, WIRED_REMINDER_ONLY_DEFAULT, 0, 1);
            currentCursorSpeed = readBounded(KEY_CURSOR_SPEED, CURSOR_SPEED_DEFAULT,
                CURSOR_SPEED_VERY_SLOW, CURSOR_SPEED_FAST);
            currentCursorPhysicalClick = readBounded(KEY_CURSOR_PHYSICAL_CLICK,
                CURSOR_PHYSICAL_CLICK_DEFAULT, 0, 1);
            currentCursorDoubleTap = readBounded(KEY_CURSOR_DOUBLE_TAP,
                CURSOR_DOUBLE_TAP_DEFAULT, 0, 1);
            int[] keyActions = defaultKeyActions(readBounded(KEY_CONSOLE_KEYS, 1, 0, 1) != 0,
                readBounded(KEY_RADIO_KEY, 0, 0, 1) != 0);
            for (int k = 0; k < keyActions.length; k++) {
                keyActions[k] = keyActionFromStored(
                    readBounded(KEY_KEY_ACTION_BASE + k, 0, 0, ConsoleKeyCarPlay.ACTION_COUNT), keyActions[k]);
            }
            currentKeyActions = keyActions;
            currentKeyHold = readBounded(KEY_KEY_HOLD, KEY_HOLD_DEFAULT, 0, 1);
            CarPlaySettingsServer.getInstance().start();
            publishDaemonSettings();
            CarplayBus.getInstance().sendStickyBinary(CarplayBus.CMD_UPMIX, new byte[]{(byte) currentLevel});
            CarplayBus.getInstance().sendStickyBinary(CarplayBus.CMD_SPATIAL, new byte[]{(byte) currentSpatial});
            try { SoundProcessingProfiles.sendAudioHeightCfgToHook(); } catch (Throwable ignored) { }
            show(currentSpatial, levelToChoice(currentLevel));
            showAltScreen(currentAltScreen);
            showAltUrl(currentAltUrl);
            showAltLayout(currentAltLayout);
            showAltMapView(currentAltMapView);
            showAltScale(currentAltScale);
            showAltSpeedLimit(currentAltSpeedLimit);
            showAltTraffic(currentAltTraffic);
            showRgiEnabled(currentRgiEnabled);
            showRgiFar(currentRgiFar);
            showRgiFarTiming(currentRgiFarTiming);
            showDestSharing(currentDestSharing);
            showWirelessCarPlay(currentWirelessCarPlay);
            showUsbCarPlay(currentUsbCarPlay);
            showTouchpadMode(currentTouchpadMode);
            showWifiInternet(currentWifiInternet);
            showWiredReminderOnly(currentWiredReminderOnly);
            TransportDevicePolicy.onWiredReminderPolicyChanged();
            showCursorSpeed(currentCursorSpeed);
            showCursorPhysicalClick(currentCursorPhysicalClick);
            showCursorDoubleTap(currentCursorDoubleTap);
            for (int k = 0; k < keyActions.length; k++) showKeyAction(k, keyActions[k]);
            showKeyHold(currentKeyHold);
            try {
                if (CarPlayApp.isActive()) ConsoleKeyCarPlay.install(fw);
            } catch (Throwable t) { Log.w(TAG, "console keys boot sync: " + t); }
            try {
                AppLinksManager.getInstance().start();
            } catch (Throwable t) { Log.w(TAG, "applinks boot: " + t); }
            try {
                CarPlayWlanGuard.start(framework);
            } catch (Throwable t) { Log.w(TAG, "wlan guard boot: " + t); }
            CursorPad.touchpadModeChanged();
            CursorPad.cursorSpeedChanged();
            CursorPad.clickSettingsChanged();
            requestMenuEnabledStatesSync();
            sendAltConfigToHook();
            Log.i(TAG, "boot level=" + currentLevel + " (choice=" + levelToChoice(currentLevel)
                + "), spatial=" + currentSpatial + ", altscreen=" + currentAltScreen
                + ", alt_url=" + currentAltUrl + ", alt_layout=" + currentAltLayout
                + ", alt_map_view=" + currentAltMapView + ", alt_scale=" + currentAltScale
                + ", alt_speed_limit=" + currentAltSpeedLimit + ", alt_traffic=" + currentAltTraffic
                + ", rgi=" + currentRgiEnabled + ", rgi_far=" + currentRgiFar
                + ", keys=" + formatKeyActions(keyActions) + ", key_hold=" + currentKeyHold
                + ", touchpad_mode=" + (currentTouchpadMode == TOUCHPAD_MODE_CURSOR ? "cursor" : "dpad")
                + ", cursor_speed=" + currentCursorSpeed
                + ", cursor_phys_click=" + currentCursorPhysicalClick
                + ", cursor_double_tap=" + currentCursorDoubleTap);
        } catch (Throwable t) {
            Log.w(TAG, "boot failed: " + t);
        }
    }

    /** Called by CarPlayApp off the hot device callback thread when CarPlay connects/disconnects. */
    public static void onCarPlaySessionChanged(Object device, boolean active) {
        try {
            de.audi.app.terminalmode.device.TMDevice tmDev =
                (device instanceof de.audi.app.terminalmode.device.TMDevice)
                    ? (de.audi.app.terminalmode.device.TMDevice) device : null;
            AppLinksManager.getInstance().onDeviceChanged(tmDev, active);
        } catch (Throwable t) {
            Log.w(TAG, "applinks device change: " + t);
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
        showUpmixChoice(levelToChoice(level));
        boolean sent = CarplayBus.getInstance().sendStickyBinary(CarplayBus.CMD_UPMIX, new byte[]{(byte) level});
        try { SoundProcessingProfiles.onUpmixChangedExternally(level); } catch (Throwable ignored) { }
        Log.i(TAG, "selected upmix " + level + (sent ? "" : " (queued for next hook connect)"));
    }

    /** The user toggled Spatial Audio (0=Off, 1=On) in the CarPlay settings checkbox (HMI thread). */
    public static void selectSpatial(int enable) {
        if (enable != SPATIAL_OFF && enable != SPATIAL_ON) return;
        currentSpatial = enable;
        storeKey(KEY_SPATIAL, enable);
        boolean sent = CarplayBus.getInstance().sendStickyBinary(CarplayBus.CMD_SPATIAL, new byte[]{(byte) enable});
        try { SoundProcessingProfiles.onAudioFormatPolicyChanged(); } catch (Throwable ignored) { }
        Log.i(TAG, "selected spatial " + enable + (sent ? "" : " (queued for next hook connect)"));
    }

    /** The user toggled CarPlay on Cluster (0=Off, 1=On). */
    public static void selectAltScreen(int enable) {
        if (enable != ALTSCREEN_OFF && enable != ALTSCREEN_ON) return;
        currentAltScreen = enable;
        storeKey(KEY_ALTSCREEN, enable);
        syncMenuEnabledStates();
        boolean sent = sendAltConfigToHook();
        AltScreenModule.onSettingsChanged();
        Log.i(TAG, "selected altscreen " + enable + (sent ? "" : " (queued for next hook connect)"));
    }

    /** The user picked CarPlay Map Cards policy (0=Hide when guiding, 1=Always show). */
    public static void selectAltUrl(int mode) {
        if (mode != ALT_URL_MAP_WHEN_RGI && mode != ALT_URL_CARDS_ALWAYS) return;
        currentAltUrl = mode;
        storeKey(KEY_ALT_URL, mode);
        boolean sent = sendAltConfigToHook();
        Log.i(TAG, "selected alt_url " + mode + (sent ? "" : " (queued for next hook connect)"));
    }

    /** The user picked Position (0=Left, 1=Center, 2=Right). */
    public static void selectAltLayout(int layout) {
        if (layout < ALT_LAYOUT_LEFT || layout > ALT_LAYOUT_RIGHT) return;
        currentAltLayout = layout;
        storeKey(KEY_ALT_LAYOUT, layout);
        boolean sent = sendAltConfigToHook();
        Log.i(TAG, "selected alt_layout " + layout + (sent ? "" : " (queued for next hook connect)"));
    }

    /** The user picked Apple Maps View (0=Complementary, 1=Synchronized; next CarPlay session). */
    public static void selectAltMapView(int mode) {
        if (mode != ALT_MAP_VIEW_COMPLEMENTARY && mode != ALT_MAP_VIEW_SYNCHRONIZED) return;
        currentAltMapView = mode;
        pendingAltMapView = mode;
        storeKey(KEY_ALT_MAP_VIEW, mode);
        boolean sent = sendAltConfigToHook();
        Log.i(TAG, "selected alt_map_view " + mode + (sent ? "" : " (queued for next hook connect)"));
    }

    /** The user picked Cluster Scale (0=1440x542, 1=1792x672, 2=1920x720; next CarPlay session). */
    public static void selectAltScale(int scale) {
        if (scale < ALT_SCALE_STANDARD || scale > ALT_SCALE_COMPACT) return;
        currentAltScale = scale;
        pendingAltScale = scale;
        storeKey(KEY_ALT_SCALE, scale);
        boolean sent = sendAltConfigToHook();
        Log.i(TAG, "selected alt_scale " + scale + (sent ? "" : " (queued for next hook connect)"));
    }

    /** The user picked Speed Limit Sign (0=Off, 1=On, 2=Follow iPhone); the hook re-sends the
     *  cluster URL at once when CarPlay is on the cluster. */
    public static void selectAltSpeedLimit(int mode) {
        if (mode < ALT_SPEED_LIMIT_OFF || mode > ALT_SPEED_LIMIT_USER) return;
        currentAltSpeedLimit = mode;
        pendingAltSpeedLimit = mode;
        storeKey(KEY_ALT_SPEED_LIMIT, mode);
        boolean sent = sendAltConfigToHook();
        Log.i(TAG, "selected alt_speed_limit " + mode + (sent ? "" : " (queued for next hook connect)"));
    }

    /** The user toggled Traffic (experimental) (0=Off, 1=On); re-sends the cluster URL at once. */
    public static void selectAltTraffic(int mode) {
        if (mode != ALT_TRAFFIC_OFF && mode != ALT_TRAFFIC_ON) return;
        currentAltTraffic = mode;
        pendingAltTraffic = mode;
        storeKey(KEY_ALT_TRAFFIC, mode);
        boolean sent = sendAltConfigToHook();
        Log.i(TAG, "selected alt_traffic " + mode + (sent ? "" : " (queued for next hook connect)"));
    }

    /** The user toggled Route Guidance (0=Off, 1=On), unlocking/locking the RGI sub-settings. */
    public static void selectRgiEnabled(int enable) {
        if (enable != RGI_ENABLED_OFF && enable != RGI_ENABLED_ON) return;
        currentRgiEnabled = enable;
        storeKey(KEY_RGI_ENABLED, enable);
        syncMenuEnabledStates();
        RouteGuidance.onRgiSettingsChanged();
        AltScreenModule.onSettingsChanged();
        Log.i(TAG, "selected rgi " + enable);
    }

    /** The user picked Guidance Maneuver Preview (0=Always next maneuver, 1=Follow road when far,
     *  2=Hidden until the turn is near). */
    public static void selectRgiFar(int mode) {
        if (mode != RGI_FAR_NEXT && mode != RGI_FAR_STRAIGHT && mode != RGI_FAR_HIDDEN) return;
        currentRgiFar = mode;
        storeKey(KEY_RGI_FAR, mode);
        syncMenuEnabledStates();
        RouteGuidance.onRgiSettingsChanged();
        Log.i(TAG, "selected rgi_far " + mode);
    }

    /** The user picked Preview Timing (0=Early, 1=Medium, 2=Late). */
    public static void selectRgiFarTiming(int timing) {
        if (timing < RGI_FAR_TIMING_EARLY || timing > RGI_FAR_TIMING_LATE) return;
        currentRgiFarTiming = timing;
        storeKey(KEY_RGI_FAR_TIMING, timing);
        RouteGuidance.onRgiSettingsChanged();
        Log.i(TAG, "selected rgi_far_timing " + timing);
    }

    /** The user chose Apple Maps Destination action (0=Audi Nav, 1=Stay in CarPlay). */
    public static void selectDestSharing(int mode) {
        int v = (mode == DEST_SHARING_STAY_CARPLAY) ? DEST_SHARING_STAY_CARPLAY : DEST_SHARING_AUDI_NAV;
        currentDestSharing = v;
        storeKey(KEY_DEST_SHARING, v);
        Log.i(TAG, "selected destination sharing mode " + v);
    }

    public static void selectWirelessCarPlay(int enable) {
        selectWirelessCarPlay(enable, 0);
    }

    public static void selectWirelessCarPlay(int enable, int terminal) {
        int v = enable != 0 ? 1 : 0;
        currentWirelessCarPlay = v;
        wirelessCarPlayLoaded = true;
        storeKey(KEY_WIRELESS_CARPLAY, v);
        publishDaemonSettings();
        syncMenuEnabledStates();
        try { CarPlayBtProfileGuard.onSettingsChanged(); } catch (Throwable t) { /* ignore */ }
        try { CarPlayWlanGuard.onSettingsChanged(); } catch (Throwable t) { /* ignore */ }
        syncWirelessSsidWarning();
        if (v != 0 && CarPlayWlanGuard.isSsidHiddenWarningActive()) {
            showWlanLockedPopup(terminal >= 0 ? terminal : 0, POPUP_WLAN_SSID_HIDDEN_WARN);
        }
        Log.i(TAG, "selected wireless_carplay " + v);
    }

    public static void selectUsbCarPlay(int enable) {
        int v = enable != 0 ? 1 : 0;
        currentUsbCarPlay = v;
        storeKey(KEY_USB_CARPLAY, v);
        publishDaemonSettings();
        Log.i(TAG, "selected usb_carplay " + v);
    }

    public static void selectWifiInternet(int enable) {
        int v = enable != 0 ? 1 : 0;
        currentWifiInternet = v;
        storeKey(KEY_WIFI_INTERNET, v);
        publishDaemonSettings();
        Log.i(TAG, "selected wifi_internet " + v);
    }

    /** The user toggled "Wired CarPlay Reminder Only" (0=stock wireless reminder, 1=wired only). */
    public static void selectWiredReminderOnly(int enable) {
        int v = enable != 0 ? 1 : 0;
        currentWiredReminderOnly = v;
        storeKey(KEY_WIRED_REMINDER_ONLY, v);
        showWiredReminderOnly(v);
        TransportDevicePolicy.onWiredReminderPolicyChanged();
        Log.i(TAG, "selected wired_reminder_only " + v);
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

    /** The user picked Cursor Speed (0=Very Slow, 1=Slow, 2=Normal, 3=Fast). Applies live. */
    public static void selectCursorSpeed(int speed) {
        if (speed < CURSOR_SPEED_VERY_SLOW || speed > CURSOR_SPEED_FAST) return;
        currentCursorSpeed = speed;
        storeKey(KEY_CURSOR_SPEED, speed);
        try { CursorPad.cursorSpeedChanged(); }
        catch (Throwable t) { Log.w(TAG, "cursor speed sync: " + t); }
        Log.i(TAG, "selected cursor_speed " + speed + " (gain=" + cursorGain() + ")");
    }

    /** The user toggled Physical Click (0=stock rotary select, 1=click under cursor). Applies live. */
    public static void selectCursorPhysicalClick(int enable) {
        int v = enable != 0 ? 1 : 0;
        currentCursorPhysicalClick = v;
        storeKey(KEY_CURSOR_PHYSICAL_CLICK, v);
        showCursorPhysicalClick(v);
        try { CursorPad.clickSettingsChanged(); }
        catch (Throwable t) { Log.w(TAG, "cursor physical click sync: " + t); }
        Log.i(TAG, "selected cursor_phys_click " + v);
    }

    /** The user toggled Double-Tap to Click (0=Off, 1=On). Applies live. */
    public static void selectCursorDoubleTap(int enable) {
        int v = enable != 0 ? 1 : 0;
        currentCursorDoubleTap = v;
        storeKey(KEY_CURSOR_DOUBLE_TAP, v);
        showCursorDoubleTap(v);
        try { CursorPad.clickSettingsChanged(); }
        catch (Throwable t) { Log.w(TAG, "cursor double-tap sync: " + t); }
        Log.i(TAG, "selected cursor_double_tap " + v);
    }

    /** "MENU=0 BACK=0 NAV=2 ..." for the log. */
    static String formatKeyActions(int[] actions) {
        StringBuffer sb = new StringBuffer();
        for (int k = 0; k < actions.length; k++) {
            if (k > 0) sb.append(' ');
            sb.append(ConsoleKeyCarPlay.keyName(k)).append('=').append(actions[k]);
        }
        return sb.toString();
    }

    /** The user chose what a short press of a console key opens (ConsoleKeyCarPlay.ACTION_*). */
    public static void selectKeyAction(int key, int action) {
        if (!ConsoleKeyCarPlay.validKey(key) || !ConsoleKeyCarPlay.validAction(action)) return;
        int[] actions = (int[]) currentKeyActions.clone();
        actions[key] = action;
        currentKeyActions = actions;
        storeKey(KEY_KEY_ACTION_BASE + key, action + 1);
        syncMenuEnabledStates();
        Log.i(TAG, "selected key " + ConsoleKeyCarPlay.keyName(key) + " action " + action);
    }

    /** The user toggled "hold a mapped key for its car function" (0=Off, 1=On). */
    public static void selectKeyHold(int enable) {
        int v = enable != 0 ? 1 : 0;
        currentKeyHold = v;
        storeKey(KEY_KEY_HOLD, v);
        Log.i(TAG, "selected key hold " + v);
    }

    private static void requestMenuEnabledStatesSync() {
        try {
            IFrameworkAccess f = fw;
            if (f == null) f = lastFactoryFw;
            EventDispatcher dispatcher = (f != null && f.getHMIService() != null)
                ? f.getHMIService().getEventDispatcher() : null;
            if (dispatcher == null) return;
            if (dispatcher.isDispatchThread()) {
                syncMenuEnabledStates();
            } else {
                dispatcher.postEvent(new RunnableEvent(new Runnable() {
                    public void run() { syncMenuEnabledStates(); }
                }));
            }
        } catch (Throwable t) { /* ignore */ }
    }

    /** Called by CarPlayWlanGuard (may be off the HMI EDT) when hidden-SSID warning state flips.
     *  Never touches widgets off-EDT: if no EventDispatcher is available yet, defers until the
     *  next screen connection or menu sync on the HMI thread. */
    static void requestWirelessSsidWarningSync() {
        try {
            if (wirelessCarPlayMenuItem == null) return;
            IFrameworkAccess f = fw;
            if (f == null) f = lastFactoryFw;
            EventDispatcher dispatcher = (f != null && f.getHMIService() != null)
                ? f.getHMIService().getEventDispatcher() : null;
            if (dispatcher == null) return;
            if (dispatcher.isDispatchThread()) {
                syncWirelessSsidWarning();
            } else {
                dispatcher.postEvent(new RunnableEvent(new Runnable() {
                    public void run() { syncWirelessSsidWarning(); }
                }));
            }
        } catch (Throwable t) { /* ignore */ }
    }

    /** HMI thread only. Updates Wireless CarPlay row Infoline between normal hint and hidden-SSID warning. */
    static void syncWirelessSsidWarning() {
        try {
            MenuItemController item = wirelessCarPlayMenuItem;
            if (item == null) return;
            int want = CarPlayWlanGuard.sampleSsidHiddenWarningForUi()
                ? TEXT_WIRELESS_SSID_HIDDEN_WARN : TEXT_WIRELESS_CARPLAY_HINT;
            if (item.getInfolineTextIdEnabled() != want) {
                item.setInfolineTextIdEnabled(want);
            }
        } catch (Throwable t) { /* ignore */ }
    }

    static void syncMenuEnabledStates() {
        try {
            boolean wirelessOn = (currentWirelessCarPlay != 0);
            boolean clusterOn = (currentAltScreen == ALTSCREEN_ON);
            boolean rgiOn = (currentRgiEnabled == RGI_ENABLED_ON);
            syncWirelessSsidWarning();
            MenuItemController wifiInetItem = wifiInternetMenuItem;
            if (wifiInetItem != null) wifiInetItem.setEnabled(wirelessOn);
            MenuItemController layoutItem = altLayoutMenuItem;
            if (layoutItem != null) layoutItem.setEnabled(clusterOn);
            MenuItemController mapViewItem = altMapViewMenuItem;
            if (mapViewItem != null) mapViewItem.setEnabled(clusterOn);
            MenuItemController scaleItem = altScaleMenuItem;
            if (scaleItem != null) scaleItem.setEnabled(clusterOn);
            MenuItemController speedLimitItem = altSpeedLimitMenuItem;
            if (speedLimitItem != null) speedLimitItem.setEnabled(clusterOn);
            MenuItemController trafficItem = altTrafficMenuItem;
            if (trafficItem != null) trafficItem.setEnabled(clusterOn);
            MenuItemController urlItem = altUrlMenuItem;
            if (urlItem != null) urlItem.setEnabled(clusterOn && rgiOn);
            MenuItemController farItem = rgiFarMenuItem;
            if (farItem != null) farItem.setEnabled(rgiOn);
            MenuItemController timingItem = rgiFarTimingMenuItem;
            if (timingItem != null) timingItem.setEnabled(rgiOn && currentRgiFar != RGI_FAR_NEXT);
            boolean cursorOn = (currentTouchpadMode == TOUCHPAD_MODE_CURSOR);
            MenuItemController speedItem = cursorSpeedMenuItem;
            if (speedItem != null) speedItem.setEnabled(cursorOn);
            MenuItemController physClickItem = cursorPhysicalClickMenuItem;
            if (physClickItem != null) physClickItem.setEnabled(cursorOn);
            MenuItemController doubleTapItem = cursorDoubleTapMenuItem;
            if (doubleTapItem != null) doubleTapItem.setEnabled(cursorOn);
            MenuItemController holdItem = keyHoldMenuItem;
            if (holdItem != null) {
                int[] actions = currentKeyActions;
                boolean mapped = false;
                for (int k = 0; k < actions.length; k++) {
                    if (actions[k] != ConsoleKeyCarPlay.ACTION_OFF) mapped = true;
                }
                holdItem.setEnabled(mapped);
            }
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
            if (f == null) f = SoundControlUi.getFramework();
            if (f != null) f.getStorageMgr().setInt(NAMESPACE, key, val);
            else Log.w(TAG, "key " + key + " not stored: no framework yet");
        } catch (Throwable t) {
            Log.w(TAG, "store key " + key + " failed: " + t);
        }
    }

    private static int read() {
        return readBounded(KEY_UPMIX, UPMIX_DEFAULT, 0, COUNT - 1);
    }

    private static int readSpatial() {
        return readBounded(KEY_SPATIAL, SPATIAL_DEFAULT, 0, 1);
    }

    private static int readBounded(int key, int def, int min, int max) {
        try {
            IFrameworkAccess f = fw;
            if (f == null) f = SoundControlUi.getFramework();
            IStorageAccess s = f != null ? f.getStorageMgr() : null;
            int v = s != null ? s.getInt(NAMESPACE, key, def) : def;
            return (v >= min && v <= max) ? v : def;
        } catch (Throwable t) {
            return def;
        }
    }

    /** Format daemon settings snapshot pushed over CarPlaySettingsServer (:19811). */
    public static String formatDaemonSettings(int wireless, int usb, int wifiInternet,
                                              int autoConnect, int hfpActive) {
        return "wireless_carplay=" + (wireless != 0 ? 1 : 0)
             + "\nusb_carplay=" + (usb != 0 ? 1 : 0)
             + "\nwifi_internet=" + (wifiInternet != 0 ? 1 : 0)
             + "\nauto_connect=" + (autoConnect != 0 ? 1 : 0)
             + "\nhfp_active=" + (hfpActive != 0 ? 1 : 0)
             + "\n---\n";
    }

    /** Same snapshot plus the MMI power standby flag (older daemons ignore unknown keys). */
    public static String formatDaemonSettings(int wireless, int usb, int wifiInternet,
                                              int autoConnect, int hfpActive, int standby) {
        return "wireless_carplay=" + (wireless != 0 ? 1 : 0)
             + "\nusb_carplay=" + (usb != 0 ? 1 : 0)
             + "\nwifi_internet=" + (wifiInternet != 0 ? 1 : 0)
             + "\nauto_connect=" + (autoConnect != 0 ? 1 : 0)
             + "\nhfp_active=" + (hfpActive != 0 ? 1 : 0)
             + "\nstandby=" + (standby != 0 ? 1 : 0)
             + "\n---\n";
    }

    /** Format hook/cluster settings lines (pure helper kept for diagnostics/tests). */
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

    public static void showAltMapView(int mode) {
        try {
            int v = (mode == ALT_MAP_VIEW_SYNCHRONIZED)
                ? ALT_MAP_VIEW_SYNCHRONIZED : ALT_MAP_VIEW_COMPLEMENTARY;
            pendingAltMapView = v;
            ChoiceModel m = altMapViewModel;
            if (m != null) m.setValue(v);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    public static void showAltScale(int scale) {
        try {
            int v = (scale >= ALT_SCALE_STANDARD && scale <= ALT_SCALE_COMPACT)
                ? scale : ALT_SCALE_DEFAULT;
            pendingAltScale = v;
            ChoiceModel m = altScaleModel;
            if (m != null) m.setValue(v);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    public static void showAltSpeedLimit(int mode) {
        try {
            int v = (mode >= ALT_SPEED_LIMIT_OFF && mode <= ALT_SPEED_LIMIT_USER)
                ? mode : ALT_SPEED_LIMIT_DEFAULT;
            pendingAltSpeedLimit = v;
            ChoiceModel m = altSpeedLimitModel;
            if (m != null) m.setValue(v);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    public static void showAltTraffic(int mode) {
        try {
            int v = (mode == ALT_TRAFFIC_ON) ? ALT_TRAFFIC_ON : ALT_TRAFFIC_OFF;
            pendingAltTraffic = v;
            ChoiceModel m = altTrafficModel;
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
            int v = (mode < 0 || mode > RGI_FAR_HIDDEN) ? RGI_FAR_NEXT : mode;
            pendingRgiFar = v;
            ChoiceModel m = rgiFarModel;
            if (m != null) m.setValue(v);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    public static void showRgiFarTiming(int timing) {
        try {
            int v = (timing < RGI_FAR_TIMING_EARLY || timing > RGI_FAR_TIMING_LATE)
                ? RGI_FAR_TIMING_DEFAULT : timing;
            pendingRgiFarTiming = v;
            ChoiceModel m = rgiFarTimingModel;
            if (m != null) m.setValue(v);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    public static void showDestSharing(int mode) {
        try {
            int v = (mode == DEST_SHARING_STAY_CARPLAY) ? DEST_SHARING_STAY_CARPLAY : DEST_SHARING_AUDI_NAV;
            pendingDestSharing = v;
            ChoiceModel m = destSharingModel;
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

    public static void showKeyAction(int key, int action) {
        try {
            if (!ConsoleKeyCarPlay.validKey(key) || !ConsoleKeyCarPlay.validAction(action)) return;
            ChoiceModel m = keyActionModels[key];
            if (m != null) m.setValue(action);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    public static void showKeyHold(int enable) {
        try {
            int v = enable != 0 ? 1 : 0;
            pendingKeyHold = v;
            ChoiceModel m = keyHoldModel;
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

    public static void showWifiInternet(int enable) {
        try {
            int v = enable != 0 ? 1 : 0;
            pendingWifiInternet = v;
            ChoiceModel m = wifiInternetModel;
            if (m != null) m.setValue(v);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    public static void showWiredReminderOnly(int enable) {
        try {
            int v = enable != 0 ? 1 : 0;
            pendingWiredReminderOnly = v;
            ChoiceModel m = wiredReminderOnlyModel;
            if (m != null) m.setValue(v);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    public static void showCursorSpeed(int speed) {
        try {
            int v = (speed >= CURSOR_SPEED_VERY_SLOW && speed <= CURSOR_SPEED_FAST) ? speed : CURSOR_SPEED_DEFAULT;
            pendingCursorSpeed = v;
            ChoiceModel m = cursorSpeedModel;
            if (m != null) m.setValue(v);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    public static void showCursorPhysicalClick(int enable) {
        try {
            int v = enable != 0 ? 1 : 0;
            pendingCursorPhysicalClick = v;
            ChoiceModel m = cursorPhysicalClickModel;
            if (m != null) m.setValue(v);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    public static void showCursorDoubleTap(int enable) {
        try {
            int v = enable != 0 ? 1 : 0;
            pendingCursorDoubleTap = v;
            ChoiceModel m = cursorDoubleTapModel;
            if (m != null) m.setValue(v);
        } catch (Throwable t) { /* UI mirror only */ }
    }

    static final class Bank extends ConnectivityModelBank {
        private static final int[] EXTRA_MODELS = new int[]{
            MODEL_SPATIAL, MODEL_UPMIX, MODEL_ALTSCREEN, MODEL_ALT_URL,
            MODEL_ALT_LAYOUT, MODEL_ALT_MAP_VIEW, MODEL_ALT_SCALE, MODEL_ALT_SPEED_LIMIT, MODEL_ALT_TRAFFIC, MODEL_RGI_ENABLED, MODEL_RGI_FAR, MODEL_RGI_FAR_TIMING,
            MODEL_DEST_SHARING,
            MODEL_WIRELESS_CARPLAY, MODEL_USB_CARPLAY,
            MODEL_TOUCHPAD_MODE, MODEL_WIFI_INTERNET, MODEL_WIRED_REMINDER_ONLY, MODEL_CURSOR_SPEED,
            MODEL_CURSOR_PHYSICAL_CLICK, MODEL_CURSOR_DOUBLE_TAP,
            MODEL_KEY_ACTION_BASE, MODEL_KEY_ACTION_BASE + 1, MODEL_KEY_ACTION_BASE + 2,
            MODEL_KEY_ACTION_BASE + 3, MODEL_KEY_ACTION_BASE + 4, MODEL_KEY_ACTION_BASE + 5,
            MODEL_KEY_HOLD
        };

        Bank() {
            int need = INDEX_ALT_TRAFFIC + 1;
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
            if (i == INDEX_ALT_MAP_VIEW) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_ALT_MAP_VIEW);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = (value == ALT_MAP_VIEW_SYNCHRONIZED)
                                ? ALT_MAP_VIEW_SYNCHRONIZED : ALT_MAP_VIEW_COMPLEMENTARY;
                            m.setValue(v);
                            selectAltMapView(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingAltMapView);
                this.models[i] = m;
                altMapViewModel = m;
                return;
            }
            if (i == INDEX_ALT_SCALE) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_ALT_SCALE);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = (value >= ALT_SCALE_STANDARD && value <= ALT_SCALE_COMPACT)
                                ? value : ALT_SCALE_DEFAULT;
                            m.setValue(v);
                            selectAltScale(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingAltScale);
                this.models[i] = m;
                altScaleModel = m;
                return;
            }
            if (i == INDEX_ALT_SPEED_LIMIT) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_ALT_SPEED_LIMIT);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = (value >= ALT_SPEED_LIMIT_OFF && value <= ALT_SPEED_LIMIT_USER)
                                ? value : ALT_SPEED_LIMIT_DEFAULT;
                            m.setValue(v);
                            selectAltSpeedLimit(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingAltSpeedLimit);
                this.models[i] = m;
                altSpeedLimitModel = m;
                return;
            }
            if (i == INDEX_ALT_TRAFFIC) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_ALT_TRAFFIC);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = (value == ALT_TRAFFIC_ON) ? ALT_TRAFFIC_ON : ALT_TRAFFIC_OFF;
                            m.setValue(v);
                            selectAltTraffic(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingAltTraffic);
                this.models[i] = m;
                altTrafficModel = m;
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
                            int v = (value < 0 || value > RGI_FAR_HIDDEN) ? RGI_FAR_NEXT : value;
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
            if (i == INDEX_RGI_FAR_TIMING) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_RGI_FAR_TIMING);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = (value < RGI_FAR_TIMING_EARLY || value > RGI_FAR_TIMING_LATE)
                                ? RGI_FAR_TIMING_DEFAULT : value;
                            m.setValue(v);
                            selectRgiFarTiming(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingRgiFarTiming);
                this.models[i] = m;
                rgiFarTimingModel = m;
                return;
            }
            if (i == INDEX_DEST_SHARING) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_DEST_SHARING);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = (value == DEST_SHARING_STAY_CARPLAY)
                                ? DEST_SHARING_STAY_CARPLAY : DEST_SHARING_AUDI_NAV;
                            m.setValue(v);
                            selectDestSharing(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingDestSharing);
                this.models[i] = m;
                destSharingModel = m;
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
                            selectWirelessCarPlay(v, terminal >= 0 ? terminal : 0);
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
            if (i == INDEX_WIFI_INTERNET) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_WIFI_INTERNET);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = value != 0 ? 1 : 0;
                            m.setValue(v);
                            selectWifiInternet(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingWifiInternet);
                this.models[i] = m;
                wifiInternetModel = m;
                return;
            }
            if (i == INDEX_WIRED_REMINDER_ONLY) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_WIRED_REMINDER_ONLY);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = value != 0 ? 1 : 0;
                            m.setValue(v);
                            selectWiredReminderOnly(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingWiredReminderOnly);
                this.models[i] = m;
                wiredReminderOnlyModel = m;
                return;
            }
            if (i == INDEX_CURSOR_SPEED) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_CURSOR_SPEED);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = (value >= CURSOR_SPEED_VERY_SLOW && value <= CURSOR_SPEED_FAST)
                                ? value : CURSOR_SPEED_DEFAULT;
                            m.setValue(v);
                            selectCursorSpeed(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingCursorSpeed);
                this.models[i] = m;
                cursorSpeedModel = m;
                return;
            }
            if (i == INDEX_CURSOR_PHYSICAL_CLICK) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_CURSOR_PHYSICAL_CLICK);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = value != 0 ? 1 : 0;
                            m.setValue(v);
                            selectCursorPhysicalClick(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingCursorPhysicalClick);
                this.models[i] = m;
                cursorPhysicalClickModel = m;
                return;
            }
            if (i == INDEX_CURSOR_DOUBLE_TAP) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_CURSOR_DOUBLE_TAP);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = value != 0 ? 1 : 0;
                            m.setValue(v);
                            selectCursorDoubleTap(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingCursorDoubleTap);
                this.models[i] = m;
                cursorDoubleTapModel = m;
                return;
            }
            if (i >= INDEX_KEY_ACTION_BASE && i < INDEX_KEY_ACTION_BASE + ConsoleKeyCarPlay.KEY_COUNT) {
                if (this.models[i] != null) return;
                final int key = i - INDEX_KEY_ACTION_BASE;
                final ChoiceModel m = new ChoiceModel(MODEL_KEY_ACTION_BASE + key);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            if (!ConsoleKeyCarPlay.validAction(value)) return;
                            m.setValue(value);
                            selectKeyAction(key, value);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(keyAction(key));
                this.models[i] = m;
                keyActionModels[key] = m;
                return;
            }
            if (i == INDEX_KEY_HOLD) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_KEY_HOLD);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            int v = value != 0 ? 1 : 0;
                            m.setValue(v);
                            selectKeyHold(v);
                        } catch (Throwable t) { /* never into the HMI thread */ }
                    }
                });
                m.setValue(pendingKeyHold);
                this.models[i] = m;
                keyHoldModel = m;
                return;
            }
            if (i == INDEX_WLAN_MODE) {
                if (this.models[i] != null) return;
                this.models[i] = new WlanLockedChoiceModel(MODEL_WLAN_MODE, POPUP_WLAN_OFF_LOCKED);
                return;
            }
            if (i == INDEX_WLAN_VISIBILITY) {
                if (this.models[i] != null) return;
                this.models[i] = new WlanLockedChoiceModel(MODEL_WLAN_VISIBILITY, POPUP_WLAN_VIS_LOCKED);
                return;
            }
            super.createModel(i);
        }
    }

    /** Wraps stock WLAN ON/OFF (2500229) and SSID visibility (2500020) ChoiceModels.
     *  When Wireless CarPlay is installed and enabled, blocks manual OFF/Hidden clicks
     *  before they reach WlanMode / AbstractHotSpotProfile (so connectionmanager never
     *  tears down uap0), forces the widget back to its current value, and shows a hint
     *  partial popup. Direct DSI updates via setValue() pass through unmodified. */
    static final class WlanLockedChoiceModel extends ChoiceModel {
        private final int popupId;

        WlanLockedChoiceModel(int id, int popupId) {
            super(id);
            this.popupId = popupId;
        }

        public void itemSelected(int value, int terminal) {
            if (value == 0 && CarPlayWlanGuard.isWlanLockActive()) {
                int restore = getValue();
                boolean prev = isForceUpdateEnabled();
                forceUpdate(true);
                try {
                    setValue(restore);
                } finally {
                    forceUpdate(prev);
                }
                showWlanLockedPopup(terminal >= 0 ? terminal : 0, this.popupId);
                return;
            }
            super.itemSelected(value, terminal);
        }
    }

    static void showWlanLockedPopup(int terminal, int popupId) {
        try {
            IFrameworkAccess f = fw;
            if (f == null) f = lastFactoryFw;
            if (f == null) f = SoundControlUi.getFramework();
            HMIService hmi = (f != null) ? f.getHMIService() : null;
            if (hmi == null) hmi = AbstractModelBank.getHMIservice();
            if (hmi == null) return;
            /* FwHMI.showPartialPopup marshals onto the EDT when needed and calls
             * showPopupAndRepaintScreen(popupId) (matching stock style-1 popups). */
            hmi.showPartialPopup(terminal, popupId);
        } catch (Throwable t) {
            Log.w(TAG, "showWlanLockedPopup(" + popupId + ") failed: " + t);
        }
    }

    static void updateScreenTitle(AbstractScreenWidget screen, int titleTextId) {
        if (screen == null) return;
        TitleBarWidget titleBar = findTitleBar(screen);
        if (titleBar == null) return;
        if (applyTitleText(titleBar, titleBar.getTitleWidgets(), titleTextId, false)) return;
        if (applyTitleText(titleBar, titleBar.getBreadcrumbWidgets(), titleTextId, true)) return;
        for (int j = 0; j < titleBar.getChildrenSize(); j++) {
            AbstractWidget w = titleBar.getChild(j);
            if (setLabelTextId(titleBar, w, titleTextId, false)) return;
        }
    }

    public static int getScreenTitleTextId(AbstractScreenWidget screen) {
        if (screen == null) return -1;
        TitleBarWidget titleBar = findTitleBar(screen);
        if (titleBar == null) return -1;
        List titles = titleBar.getTitleWidgets();
        if (titles == null) return -1;
        for (int i = 0; i < titles.size(); i++) {
            Object w = titles.get(i);
            if (w instanceof LabelController) {
                int[] ids = ((LabelController) w).getTextIds();
                if (ids != null && ids.length > 0) return ids[0];
            }
        }
        return -1;
    }

    public static int getScreenBreadcrumbTextId(AbstractScreenWidget screen) {
        if (screen == null) return -1;
        TitleBarWidget titleBar = findTitleBar(screen);
        if (titleBar == null) return -1;
        List crumbs = titleBar.getBreadcrumbWidgets();
        if (crumbs == null) return -1;
        for (int i = 0; i < crumbs.size(); i++) {
            Object w = crumbs.get(i);
            if (w instanceof LabelController) {
                int[] ids = ((LabelController) w).getTextIds();
                if (ids != null && ids.length > 0) return ids[0];
            }
        }
        return -1;
    }

    /** Capture full textId arrays for EVERY breadcrumb LabelController (multi-slot ChoiceModel + secondary Media/Radio crumbs). */
    public static int[][] getScreenBreadcrumbTextIds(AbstractScreenWidget screen) {
        if (screen == null) return null;
        TitleBarWidget titleBar = findTitleBar(screen);
        if (titleBar == null) return null;
        List crumbs = titleBar.getBreadcrumbWidgets();
        if (crumbs == null || crumbs.isEmpty()) return null;
        int[][] saved = new int[crumbs.size()][];
        for (int i = 0; i < crumbs.size(); i++) {
            Object w = crumbs.get(i);
            if (w instanceof LabelController) {
                int[] ids = ((LabelController) w).getTextIds();
                if (ids != null) {
                    int[] copy = new int[ids.length];
                    System.arraycopy(ids, 0, copy, 0, ids.length);
                    saved[i] = copy;
                }
            }
        }
        return saved;
    }

    public static void restoreScreenTitleAndBreadcrumbs(AbstractScreenWidget screen,
                                                        int titleTextId,
                                                        int[][] savedBreadcrumbs) {
        if (screen == null) return;
        TitleBarWidget titleBar = findTitleBar(screen);
        if (titleBar == null) return;
        if (savedBreadcrumbs != null) {
            List crumbs = titleBar.getBreadcrumbWidgets();
            if (crumbs != null) {
                int count = Math.min(crumbs.size(), savedBreadcrumbs.length);
                for (int i = 0; i < count; i++) {
                    if (savedBreadcrumbs[i] != null) {
                        int[] copy = new int[savedBreadcrumbs[i].length];
                        System.arraycopy(savedBreadcrumbs[i], 0, copy, 0, copy.length);
                        setLabelTextIds(titleBar, (AbstractWidget) crumbs.get(i), copy);
                    }
                }
            }
        }
        if (applyTitleText(titleBar, titleBar.getTitleWidgets(), titleTextId, false)) return;
        for (int j = 0; j < titleBar.getChildrenSize(); j++) {
            AbstractWidget w = titleBar.getChild(j);
            if (setLabelTextId(titleBar, w, titleTextId, false)) return;
        }
    }

    public static void updateScreenTitleAndBreadcrumb(AbstractScreenWidget screen, int titleTextId, int breadcrumbTextId) {
        if (screen == null) return;
        TitleBarWidget titleBar = findTitleBar(screen);
        if (titleBar == null) return;
        if (breadcrumbTextId > 0) {
            /* Update ALL breadcrumb labels and preserve multi-slot ChoiceModel array lengths. */
            applyTitleText(titleBar, titleBar.getBreadcrumbWidgets(), breadcrumbTextId, true);
        }
        if (applyTitleText(titleBar, titleBar.getTitleWidgets(), titleTextId, false)) return;
        for (int j = 0; j < titleBar.getChildrenSize(); j++) {
            AbstractWidget w = titleBar.getChild(j);
            if (setLabelTextId(titleBar, w, titleTextId, false)) return;
        }
    }

    private static TitleBarWidget findTitleBar(AbstractScreenWidget screen) {
        ScreenMainArea area = screen.getTitleArea();
        AbstractWidgetController titleArea = area != null ? area.getScreenAreaWidget() : null;
        if (titleArea != null && titleArea.getChildrenSize() > 0
                && titleArea.getChild(0) instanceof TitleBarWidget) {
            return (TitleBarWidget) titleArea.getChild(0);
        }
        for (int i = 0; i < screen.getChildrenSize(); i++) {
            AbstractWidget child = screen.getChild(i);
            if (child instanceof TitleBarWidget) {
                return (TitleBarWidget) child;
            }
            if (child instanceof AbstractWidgetController) {
                AbstractWidgetController ctrl = (AbstractWidgetController) child;
                if (ctrl.getChildrenSize() > 0 && ctrl.getChild(0) instanceof TitleBarWidget) {
                    return (TitleBarWidget) ctrl.getChild(0);
                }
            }
        }
        return null;
    }

    private static boolean applyTitleText(TitleBarWidget titleBar, List widgets, int titleTextId, boolean updateAll) {
        if (widgets == null) return false;
        boolean updated = false;
        for (int i = 0; i < widgets.size(); i++) {
            if (setLabelTextId(titleBar, (AbstractWidget) widgets.get(i), titleTextId, updateAll)) {
                updated = true;
                if (!updateAll) return true;
            }
        }
        return updated;
    }

    private static boolean setLabelTextId(TitleBarWidget titleBar, AbstractWidget w, int titleTextId, boolean preserveSlots) {
        if (!(w instanceof LabelController)) return false;
        LabelController lbl = (LabelController) w;
        int len = 1;
        if (preserveSlots) {
            int[] cur = lbl.getTextIds();
            if (cur != null && cur.length > 1) len = cur.length;
        }
        int[] next = new int[len];
        for (int i = 0; i < len; i++) next[i] = titleTextId;
        return setLabelTextIds(titleBar, lbl, next);
    }

    private static boolean setLabelTextIds(TitleBarWidget titleBar, AbstractWidget w, int[] ids) {
        if (!(w instanceof LabelController) || ids == null) return false;
        LabelController lbl = (LabelController) w;
        lbl.setTextIds(ids);
        if (lbl.isConnected()) {
            lbl.updateContent();
            titleBar.invalidateChildrenBounds();
        }
        return true;
    }

    static final class Factory extends ConnectivityScreenFactory {
        /* Exact 5x9 EvoHigh palette from stock SystemScreenBag6.fUNCTIONNOTALLOWEDWHILEDRIVING (191). */
        private static final int[][] HINT_POPUP_PALETTES = new int[][]{
            { -1, -16777216, -1, -1, -6645094, -5592406, -4868683, -6645094, -1 },
            { -1, -16777216, -65511, -5546136, -6645094, -5592406, -4868683, -6645094, -4703671 },
            { -1, -16777216, -19456, -6123155, -6645094, -5592406, -4868683, -6645094, -6123155 },
            { -1, -16777216, -14775126, -9594974, -6645094, -5592406, -4868683, -6645094, -9594974 },
            { -1, -16777216, -10180096, -9200779, -6645094, -5592406, -4868683, -6645094, -9200779 }
        };
        private static final int WLAN_POPUP_AUTO_HIDE_MS = 4000;

        Factory(IFrameworkAccess fw) {
            super(fw);
            lastFactory = this;
            if (fw != null) lastFactoryFw = fw;
        }

        public IPartialPopupController[] getPartialPopupStubs(int terminal) {
            IPartialPopupController[] base = super.getPartialPopupStubs(terminal);
            try {
                int n = (base != null) ? base.length : 0;
                IPartialPopupController[] out = new IPartialPopupController[n + 3];
                if (n > 0) System.arraycopy(base, 0, out, 0, n);
                out[n] = new PartialPopupStub(
                    POPUP_WLAN_OFF_LOCKED, -1, -1, 155, 0, 4, true, 7, terminal, 1, null, false, true);
                out[n + 1] = new PartialPopupStub(
                    POPUP_WLAN_VIS_LOCKED, -1, -1, 155, 0, 4, true, 7, terminal, 1, null, false, true);
                out[n + 2] = new PartialPopupStub(
                    POPUP_WLAN_SSID_HIDDEN_WARN, -1, -1, 155, 0, 4, true, 7, terminal, 1, null, false, true);
                return out;
            } catch (Throwable t) {
                Log.w(TAG, "getPartialPopupStubs fallback: " + t);
                return base;
            }
        }

        public IPartialPopupController getPartialPopup(int id, int terminal) {
            if (id == POPUP_WLAN_OFF_LOCKED) {
                return buildWlanLockedPopup(id, TEXT_WLAN_OFF_LOCKED_POPUP, terminal);
            }
            if (id == POPUP_WLAN_VIS_LOCKED) {
                return buildWlanLockedPopup(id, TEXT_WLAN_VIS_LOCKED_POPUP, terminal);
            }
            if (id == POPUP_WLAN_SSID_HIDDEN_WARN) {
                return buildWlanLockedPopup(id, TEXT_WLAN_SSID_HIDDEN_POPUP, terminal);
            }
            return super.getPartialPopup(id, terminal);
        }

        /* Self-contained auto-dismissing hint popup mirroring stock popup 191
         * (SystemScreenBag6.fUNCTIONNOTALLOWEDWHILEDRIVING), with zero references to
         * stock Bluetooth/WLAN models. Dismisses on knob press, Back, or after 4 s. */
        private IPartialPopupController buildWlanLockedPopup(int popupId, int textId, int terminal) {
            PartialPopupGlassplateController glass = new PartialPopupGlassplateController();
            glass.setRenderer(new PartialPopupGlassplateRendererHigh(glass));
            glass.setBounds(0, 0, 100, 100);
            glass.setSeparatorVisible(false);
            glass.setSeparatorYPosition(143);

            LabelController label = new LabelController();
            MultiLineLabelRendererHigh labelRenderer = new MultiLineLabelRendererHigh(label);
            label.setRenderer(labelRenderer);
            label.setTextIds(new int[]{ textId });
            label.setBounds(0, 0, 0, 151);
            labelRenderer.setAlignment(2, 4);

            FocusCursorController cursor = new FocusCursorController();
            cursor.setRenderer(new FocusCursorRendererHigh(cursor));
            cursor.setBounds(0, 0, 100, 100);
            cursor.setColorIndices(new int[]{ 1, 2, 4, 0 });
            cursor.setOptionsIconVisible(false);

            MenuController options = new MenuController();
            options.setRenderer(new MenuRendererHigh(options));
            options.createInfolineWidgets(new InfoLineRendererHigh());
            options.getInfoline().getInfolineRenderer().setFonts(
                FontFactory.getFonts(1, terminal, this.getFramework()));
            options.getInfolineTimer().setIdleTime(800);
            options.getInfoline().setColorIndices(new int[]{ 2, 0, 4, 3 });
            MenuLayout layout = options.getLayout();
            layout.setBackgroundInsetsVert(7);
            layout.setContentLeftOffset(12);
            layout.setContentRightOffset(25);
            layout.setContentRightOffsetSmallStage(25);
            layout.setItemsGap(9);
            layout.setOptionsIconAdditionalRightInsets(26);
            options.setBounds(0, 148, 805, 101);
            options.setCalculatePreferredSize(true);
            options.setColorIndices(new int[]{ 1, 0, 4, 0, 2, 3 });
            options.setCoordinateSets(new int[]{ 3, 0, 148, 805, 101, 551, 423, 337, 214 });
            options.add(cursor, 1);

            InstructionTextContoller content = new InstructionTextContoller();
            content.setRenderer(new CompositeRendererHigh(content));
            content.setBounds(0, 0, 100, 100);
            content.setColorIndices(new int[]{ 1, 0, 4, 0 });
            content.addHintText(label);
            content.setOptions(options);

            PartialPopupController popup = new PartialPopupController(popupId);
            popup.setScreenFactory(this);
            PartialPopupRendererHigh popupRenderer = new PartialPopupRendererHigh(popup);
            popup.setRenderer(popupRenderer);
            popupRenderer.setFonts(FontFactory.getFonts(0, terminal, this.getFramework()));
            popup.setAutoHideTime(WLAN_POPUP_AUTO_HIDE_MS);
            popup.setBounds(512, 400, 805, 263);
            popup.setColorIndices(new int[]{ 1, 2, 4, 0 });
            popup.setColorPalettes(HINT_POPUP_PALETTES);
            popup.setConsumeDDSPress(1);
            popup.setConsumeHKReturn(1);
            popup.setConsumeJoystickEast(2);
            popup.setConsumeJoystickNorth(2);
            popup.setConsumeJoystickSouth(2);
            popup.setConsumeJoystickWest(2);
            popup.setConsumeKeyTurned(4);
            popup.setContentInset(10);
            popup.setDynamicSize(true);
            popup.setGreyOutBackground(true);
            popup.setID(popupId);
            popup.setSmallStageType(3);
            popup.setStyle(1);
            popup.setSurviveScreenChange(false);
            popup.setType(7);
            popup.setZpmPriority(155);
            popup.setZpmSlot(4);
            popup.setBackgroundController(glass);
            popup.add(content);
            return popup;
        }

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
                try { installAboutToneReturnSentinel(s); }
                catch (Throwable t) { Log.w(TAG, "about tone-return sentinel failed: " + t); }
            } else if (id == SmartphoneTransportIcons.SCREEN_CM_MAIN) {
                try { SmartphoneTransportIcons.install(s); }
                catch (Throwable t) { Log.w(TAG, "cMMAIN transport icons failed: " + t); }
                try { installCmMainToneReturnSentinel(s, terminal); }
                catch (Throwable t) { Log.w(TAG, "cMMAIN tone-return sentinel failed: " + t); }
            }
            return s;
        }

        private void installAboutToneReturnSentinel(Screen s) {
            if (!(s instanceof AbstractScreenWidget)) return;
            Object mainArea = ((AbstractScreenWidget) s).getMainArea();
            if (!(mainArea instanceof AbstractWidgetController)) return;
            ContainerController sentinel = new ContainerController() {
                public void connected(InitializationContext ctx) {
                    if (ctx != null) super.connected(ctx);
                    long enteredAt = enteredFromToneAtMs;
                    enteredFromToneAtMs = 0L;
                    returnToToneArmed = (enteredAt > 0L
                        && (System.currentTimeMillis() - enteredAt) < TONE_ENTRY_WINDOW_MS);
                    skipCmMainUntilMs = 0L;
                    syncWirelessSsidWarning();
                }
                public void disconnecting() {
                    if (returnToToneArmed) {
                        returnToToneArmed = false;
                        skipCmMainUntilMs = System.currentTimeMillis() + SKIP_CM_MAIN_WINDOW_MS;
                    }
                    super.disconnecting();
                }
            };
            sentinel.setBounds(0, 0, 0, 0);
            sentinel.setVisible(false);
            ((AbstractWidgetController) mainArea).add(sentinel);
        }

        private void installCmMainToneReturnSentinel(Screen s, final int terminalId) {
            if (!(s instanceof AbstractScreenWidget)) return;
            Object mainArea = ((AbstractScreenWidget) s).getMainArea();
            if (!(mainArea instanceof AbstractWidgetController)) return;
            final IFrameworkAccess factoryFw = this.getFramework();
            ContainerController sentinel = new ContainerController() {
                public void connected(InitializationContext ctx) {
                    if (ctx != null) super.connected(ctx);
                    long until = skipCmMainUntilMs;
                    if (until <= 0L) return;
                    skipCmMainUntilMs = 0L;
                    if (System.currentTimeMillis() >= until) return;
                    final IFrameworkAccess f = (factoryFw != null) ? factoryFw : fw;
                    if (f == null || f.getHMIService() == null) return;
                    EventDispatcher d = f.getHMIService().getEventDispatcher();
                    Runnable popCmMain = new Runnable() {
                        public void run() {
                            try {
                                f.getHMIService().fireSMEventFromModelId(EVENT_HK_RETURN, terminalId);
                            } catch (Throwable t) {
                                Log.w(TAG, "skip cMMAIN HK_RETURN failed: " + t);
                            }
                        }
                    };
                    if (d != null) {
                        try { d.postEvent(new RunnableEvent(popCmMain)); }
                        catch (Throwable ignored) {}
                    } else {
                        popCmMain.run();
                    }
                }
            };
            sentinel.setBounds(0, 0, 0, 0);
            sentinel.setVisible(false);
            ((AbstractWidgetController) mainArea).add(sentinel);
        }

        public String getText(int id) {
            String dyn = AppLinksSettingsMenu.getDynamicText(id);
            if (dyn != null) {
                return dyn;
            }
            String s = super.getText(id);
            if ((s == null || s.length() == 0) && id >= TEXT_TITLE && id <= TEXT_LAST) {
                return FALLBACK_TEXTS[id - TEXT_TITLE];
            }
            return s;
        }

        public int getTextStatus(int id) {
            if (AppLinksSettingsMenu.hasDynamicText(id)) {
                return 8;
            }
            int st = super.getTextStatus(id);
            if (st == 0 && id >= TEXT_TITLE && id <= TEXT_LAST) {
                return 8;
            }
            return st;
        }

        public String getAltText(int id) {
            if (AppLinksSettingsMenu.hasDynamicText(id)) {
                return getText(id);
            }
            String s = super.getAltText(id);
            if (s == null || s.length() == 0) {
                return getText(id);
            }
            return s;
        }

        public int getAltTextStatus(int id) {
            if (AppLinksSettingsMenu.hasDynamicText(id)) {
                return 8;
            }
            int st = super.getAltTextStatus(id);
            return st != 0 ? st : getTextStatus(id);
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
            return createCheckboxItem(terminal, modelId, labelId, hintId, internalId, false);
        }

        private MenuItemController createCheckboxItem(int terminal, int modelId, int labelId,
                                                      int hintId, int internalId, boolean dolbyBadge) {
            MenuItemController item = dolbyBadge
                ? (MenuItemController) new DolbyCheckboxMenuItem()
                : new MenuItemController();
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

            AppLinksSettingsMenu nav = new AppLinksSettingsMenu(
                this.getFramework(), screen, menu, terminal,
                new AppLinksSettingsMenu.MainPageCallback() {
                    public void onMainPageRestored() {
                        syncAudioRowsEnabledState();
                        syncMenuEnabledStates();
                    }
                }
            );
            buildMainSettingsItems(screen, menu, terminal, nav);
        }

        private void buildMainSettingsItems(AbstractScreenWidget screen, MenuController menu,
                                            int terminal, AppLinksSettingsMenu nav) {
            int pos = 0;

            // --- Section 1: Connection ---
            menu.addWithPosition(createSectionHeaderItem(terminal, TEXT_SECTION_CONNECTION,
                INTERNAL_ID_SEC_CONNECTION, false), pos++);

            int wirelessHint = CarPlayWlanGuard.sampleSsidHiddenWarningForUi()
                ? TEXT_WIRELESS_SSID_HIDDEN_WARN : TEXT_WIRELESS_CARPLAY_HINT;
            MenuItemController wirelessItem = createCheckboxItem(terminal, MODEL_WIRELESS_CARPLAY,
                TEXT_WIRELESS_CARPLAY, wirelessHint, INTERNAL_ID_WIRELESS_CARPLAY);
            registerScreenView(screen, MODEL_WIRELESS_CARPLAY, wirelessItem);
            menu.addWithPosition(wirelessItem, pos++);
            wirelessCarPlayMenuItem = wirelessItem;

            MenuItemController usbItem = createCheckboxItem(terminal, MODEL_USB_CARPLAY,
                TEXT_USB_CARPLAY, TEXT_USB_CARPLAY_HINT, INTERNAL_ID_USB_CARPLAY);
            registerScreenView(screen, MODEL_USB_CARPLAY, usbItem);
            menu.addWithPosition(usbItem, pos++);

            MenuItemController wiredReminderItem = createCheckboxItem(terminal, MODEL_WIRED_REMINDER_ONLY,
                TEXT_WIRED_REMINDER_ONLY, TEXT_WIRED_REMINDER_ONLY_HINT, INTERNAL_ID_WIRED_REMINDER_ONLY);
            registerScreenView(screen, MODEL_WIRED_REMINDER_ONLY, wiredReminderItem);
            menu.addWithPosition(wiredReminderItem, pos++);

            MenuItemController wifiInternetItem = createCheckboxItem(terminal, MODEL_WIFI_INTERNET,
                TEXT_WIFI_INTERNET, TEXT_WIFI_INTERNET_HINT, INTERNAL_ID_WIFI_INTERNET);
            registerScreenView(screen, MODEL_WIFI_INTERNET, wifiInternetItem);
            menu.addWithPosition(wifiInternetItem, pos++);
            wifiInternetMenuItem = wifiInternetItem;

            // --- Section 2: Audio ---
            // Always retain the audio rows and their persisted values. Availability
            // only controls native enabled state, never the screen's widget tree.
            menu.addWithPosition(createSectionHeaderItem(terminal, TEXT_SECTION_AUDIO,
                INTERNAL_ID_SEC_AUDIO, true), pos++);

            boolean amp512 = isAmp512();
            MenuItemController spatialItem = createCheckboxItem(terminal, MODEL_SPATIAL,
                TEXT_SPATIAL, amp512 ? TEXT_SPATIAL_HINT_512 : TEXT_SPATIAL_HINT,
                INTERNAL_ID_SPATIAL, amp512);
            spatialItem.setEnabled(false);
            registerScreenView(screen, MODEL_SPATIAL, spatialItem);
            menu.addWithPosition(spatialItem, pos++);
            spatialMenuItem = spatialItem;

            MenuItemController upmixItem = createComboItem(terminal, MODEL_UPMIX,
                TEXT_UPMIX, new int[]{TEXT_UPMIX_OFF, TEXT_UPMIX_NORMAL, TEXT_UPMIX_INTENSE},
                amp512 ? TEXT_UPMIX_HINT_512 : TEXT_UPMIX_HINT, INTERNAL_ID_UPMIX);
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

            MenuItemController altMapViewItem = createComboItem(terminal, MODEL_ALT_MAP_VIEW,
                TEXT_ALT_MAP_VIEW, new int[]{TEXT_ALT_MAP_VIEW_COMPLEMENTARY, TEXT_ALT_MAP_VIEW_SYNCHRONIZED},
                TEXT_ALT_MAP_VIEW_HINT, INTERNAL_ID_ALT_MAP_VIEW);
            registerScreenView(screen, MODEL_ALT_MAP_VIEW, altMapViewItem);
            menu.addWithPosition(altMapViewItem, pos++);
            altMapViewMenuItem = altMapViewItem;

            MenuItemController altScaleItem = createComboItem(terminal, MODEL_ALT_SCALE,
                TEXT_ALT_SCALE, new int[]{
                    TEXT_ALT_SCALE_STANDARD, TEXT_ALT_SCALE_BALANCED, TEXT_ALT_SCALE_COMPACT
                }, TEXT_ALT_SCALE_HINT, INTERNAL_ID_ALT_SCALE);
            registerScreenView(screen, MODEL_ALT_SCALE, altScaleItem);
            menu.addWithPosition(altScaleItem, pos++);
            altScaleMenuItem = altScaleItem;

            MenuItemController altSpeedLimitItem = createComboItem(terminal, MODEL_ALT_SPEED_LIMIT,
                TEXT_SPEED_LIMIT, new int[]{
                    TEXT_UPMIX_OFF /* "Off" */, TEXT_SPEED_LIMIT_ON, TEXT_SPEED_LIMIT_USER
                }, TEXT_SPEED_LIMIT_HINT, INTERNAL_ID_ALT_SPEED_LIMIT);
            registerScreenView(screen, MODEL_ALT_SPEED_LIMIT, altSpeedLimitItem);
            menu.addWithPosition(altSpeedLimitItem, pos++);
            altSpeedLimitMenuItem = altSpeedLimitItem;

            MenuItemController altTrafficItem = createComboItem(terminal, MODEL_ALT_TRAFFIC,
                TEXT_TRAFFIC, new int[]{ TEXT_UPMIX_OFF /* "Off" */, TEXT_SPEED_LIMIT_ON },
                TEXT_TRAFFIC_HINT, INTERNAL_ID_ALT_TRAFFIC);
            registerScreenView(screen, MODEL_ALT_TRAFFIC, altTrafficItem);
            menu.addWithPosition(altTrafficItem, pos++);
            altTrafficMenuItem = altTrafficItem;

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
                TEXT_RGI_FAR, new int[]{TEXT_RGI_FAR_NEXT, TEXT_RGI_FAR_STRAIGHT,
                    TEXT_ALT_URL_MAP_WHEN_RGI /* "Hidden" */},
                TEXT_RGI_FAR_HINT, INTERNAL_ID_RGI_FAR);
            registerScreenView(screen, MODEL_RGI_FAR, rgiFarItem);
            menu.addWithPosition(rgiFarItem, pos++);
            rgiFarMenuItem = rgiFarItem;

            MenuItemController rgiFarTimingItem = createComboItem(terminal, MODEL_RGI_FAR_TIMING,
                TEXT_RGI_FAR_TIMING, new int[]{
                    TEXT_RGI_FAR_TIMING_EARLY, TEXT_RGI_FAR_TIMING_MEDIUM, TEXT_RGI_FAR_TIMING_LATE
                }, TEXT_RGI_FAR_TIMING_HINT, INTERNAL_ID_RGI_FAR_TIMING);
            registerScreenView(screen, MODEL_RGI_FAR_TIMING, rgiFarTimingItem);
            menu.addWithPosition(rgiFarTimingItem, pos++);
            rgiFarTimingMenuItem = rgiFarTimingItem;

            MenuItemController destSharingItem = createComboItem(terminal, MODEL_DEST_SHARING,
                TEXT_DEST_SHARING, new int[]{TEXT_DEST_SHARING_AUDI_NAV, TEXT_DEST_SHARING_CARPLAY},
                TEXT_DEST_SHARING_HINT, INTERNAL_ID_DEST_SHARING);
            registerScreenView(screen, MODEL_DEST_SHARING, destSharingItem);
            menu.addWithPosition(destSharingItem, pos++);

            // --- Section 4: Touchpad ---
            menu.addWithPosition(createSectionHeaderItem(terminal, TEXT_SECTION_TOUCHPAD,
                INTERNAL_ID_SEC_TOUCHPAD, true), pos++);

            MenuItemController touchpadModeItem = createComboItem(terminal, MODEL_TOUCHPAD_MODE,
                TEXT_TOUCHPAD_MODE, new int[]{TEXT_TOUCHPAD_MODE_CURSOR, TEXT_TOUCHPAD_MODE_DPAD},
                TEXT_TOUCHPAD_MODE_HINT, INTERNAL_ID_TOUCHPAD_MODE);
            registerScreenView(screen, MODEL_TOUCHPAD_MODE, touchpadModeItem);
            menu.addWithPosition(touchpadModeItem, pos++);

            MenuItemController cursorSpeedItem = createComboItem(terminal, MODEL_CURSOR_SPEED,
                TEXT_CURSOR_SPEED, new int[]{
                    TEXT_CURSOR_SPEED_VERY_SLOW, TEXT_CURSOR_SPEED_SLOW,
                    TEXT_CURSOR_SPEED_NORMAL, TEXT_CURSOR_SPEED_FAST
                }, TEXT_CURSOR_SPEED_HINT, INTERNAL_ID_CURSOR_SPEED);
            registerScreenView(screen, MODEL_CURSOR_SPEED, cursorSpeedItem);
            menu.addWithPosition(cursorSpeedItem, pos++);
            cursorSpeedMenuItem = cursorSpeedItem;

            MenuItemController cursorPhysicalClickItem = createCheckboxItem(terminal, MODEL_CURSOR_PHYSICAL_CLICK,
                TEXT_CURSOR_PHYSICAL_CLICK, TEXT_CURSOR_PHYSICAL_CLICK_HINT, INTERNAL_ID_CURSOR_PHYSICAL_CLICK);
            registerScreenView(screen, MODEL_CURSOR_PHYSICAL_CLICK, cursorPhysicalClickItem);
            menu.addWithPosition(cursorPhysicalClickItem, pos++);
            cursorPhysicalClickMenuItem = cursorPhysicalClickItem;

            MenuItemController cursorDoubleTapItem = createCheckboxItem(terminal, MODEL_CURSOR_DOUBLE_TAP,
                TEXT_CURSOR_DOUBLE_TAP, TEXT_CURSOR_DOUBLE_TAP_HINT, INTERNAL_ID_CURSOR_DOUBLE_TAP);
            registerScreenView(screen, MODEL_CURSOR_DOUBLE_TAP, cursorDoubleTapItem);
            menu.addWithPosition(cursorDoubleTapItem, pos++);
            cursorDoubleTapMenuItem = cursorDoubleTapItem;

            // --- Section 5: Buttons ---
            menu.addWithPosition(createSectionHeaderItem(terminal, TEXT_SECTION_BUTTONS,
                INTERNAL_ID_SEC_BUTTONS, true), pos++);

            for (int k = 0; k < ConsoleKeyCarPlay.KEY_COUNT; k++) {
                /* BACK already works as CarPlay Back on the CarPlay screen; keep slot 1 reserved. */
                if (k == ConsoleKeyCarPlay.KEY_BACK) continue;
                MenuItemController keyItem = createComboItem(terminal, MODEL_KEY_ACTION_BASE + k,
                    KEY_LABEL_TEXTS[k], KEY_ACTION_TEXTS, TEXT_KEY_HINT,
                    INTERNAL_ID_KEY_ACTION_BASE + k);
                registerScreenView(screen, MODEL_KEY_ACTION_BASE + k, keyItem);
                menu.addWithPosition(keyItem, pos++);
            }

            MenuItemController keyHoldItem = createCheckboxItem(terminal, MODEL_KEY_HOLD,
                TEXT_KEY_HOLD, TEXT_KEY_HOLD_HINT, INTERNAL_ID_KEY_HOLD);
            registerScreenView(screen, MODEL_KEY_HOLD, keyHoldItem);
            menu.addWithPosition(keyHoldItem, pos++);
            keyHoldMenuItem = keyHoldItem;

            if (nav != null) {
                menu.addWithPosition(nav.createMainEntryItem(
                    TEXT_FAV_BUTTONS, TEXT_FAV_BUTTONS_HINT, INTERNAL_ID_FAV_BUTTONS), pos++);
            }

            syncAudioRowsEnabledState();
            syncMenuEnabledStates();
        }

        private static void updateScreenTitle(AbstractScreenWidget screen, int titleTextId) {
            CarPlaySettingsUi.updateScreenTitle(screen, titleTextId);
        }

        private static void registerScreenView(AbstractScreenWidget screen, int modelId, HMIView item) {
            registerScreenViewPublic(screen, modelId, item);
        }
    }

    /** True for the shared "Wired CarPlay Reminder Only" label and hint text IDs. */
    public static boolean handlesWiredReminderText(int id) {
        return id == TEXT_WIRED_REMINDER_ONLY || id == TEXT_WIRED_REMINDER_ONLY_HINT;
    }

    /** Resolves the localized label/hint for mirrored stock reminder screens (Settings 1100076 /
     *  Tone 1000068), reading from the Connectivity string table when loaded and falling back to
     *  the built-in English strings otherwise. */
    public static String resolveWiredReminderText(int id) {
        if (!handlesWiredReminderText(id)) return null;
        Factory f = lastFactory;
        if (f != null) {
            try {
                String s = f.getText(id);
                if (s != null && s.length() > 0) return s;
            } catch (Throwable ignored) { }
        }
        return FALLBACK_TEXTS[id - TEXT_TITLE];
    }

    /** Mirrors the default-on "Wired CarPlay Reminder Only" checkbox onto a stock MMI reminder
     *  screen (Settings sETTINGSWIRELESSCHARGINGMAIN 1100076 or Tone tONEWCMAIN 1000068), sharing
     *  MODEL_WIRED_REMINDER_ONLY with CarPlay settings -> Connection. Fails safe without altering
     *  the stock screen if the Connectivity model or expected stock menu row is unavailable. */
    public static boolean attachWiredReminderRow(Screen s, IFrameworkAccess framework, int terminal, int internalId) {
        if (!(s instanceof AbstractScreenWidget)) return false;
        AbstractScreenWidget screen = (AbstractScreenWidget) s;
        HMIView[] existing = screen.findViews(MODEL_WIRED_REMINDER_ONLY);
        if (existing != null && existing.length > 0) return false;

        IFrameworkAccess f = (framework != null) ? framework : fw;
        if (f == null) f = lastFactoryFw;
        HMIService hmi = (f != null) ? f.getHMIService() : null;
        if (hmi == null) hmi = AbstractModelBank.getHMIservice();
        if (hmi == null) return false;
        try {
            if (hmi.getModel(MODEL_WIRED_REMINDER_ONLY) == null) return false;
        } catch (Throwable t) {
            return false;
        }

        /* Stock anchor: W_C_REMINDER_SIGNAL_CHOICE (1000102) exists on both 1100076 and 1000068
         * across all five supported trains (US MU1316, EU MU1329, CN MU1003/MU1301/MU1404). */
        HMIView[] anchorViews = screen.findViews(1000102);
        if (anchorViews == null || anchorViews.length == 0 || !(anchorViews[0] instanceof MenuItemController)) {
            return false;
        }
        MenuItemController anchor = (MenuItemController) anchorViews[0];
        AbstractWidget parent = anchor.getParent();
        if (!(parent instanceof MenuController)) return false;
        MenuController menu = (MenuController) parent;

        /* Prefer fonts from stock checkbox 4343 (Settings 1100076) or range 1000103 (Tone 1000068),
         * falling back to Connectivity FontFactory(0) or the anchor row's fonts. */
        de.esolutions.hmi.widgets.audi.base.eal.IWrappedFont[] fonts = findRowFonts(screen, 4343);
        if (fonts == null) fonts = findRowFonts(screen, 1000103);
        if (fonts == null && f != null) {
            try { fonts = FontFactory.getFonts(0, terminal, f); } catch (Throwable ignored) { }
        }
        if (fonts == null && anchor.getRenderer() instanceof AbstractRendererHigh) {
            fonts = ((AbstractRendererHigh) anchor.getRenderer()).getFonts();
        }

        InfolineTimerController timer = menu.getInfolineTimer();
        if (timer != null) {
            timer.setStartTimerAutomatically(true);
        }
        InfolineController infoline = menu.getInfoline();
        if (infoline != null && infoline.getInfolineRenderer() != null) {
            infoline.getInfolineRenderer().setAutoWrap(StringUtility.WRAP_MODE_STANDARD);
        }

        MenuItemController item = new MenuItemController();
        CompositeRendererHigh r = new CompositeRendererHigh(item);
        item.setRenderer(r);
        if (fonts != null) r.setFonts(fonts);
        item.setModelID(MODEL_WIRED_REMINDER_ONLY);
        item.setMapping(new int[][]{{0}, {1}});
        item.setLabelId(TEXT_WIRED_REMINDER_ONLY);
        item.setInfolineTextIdEnabled(TEXT_WIRED_REMINDER_ONLY_HINT);
        item.setHasInfolineDisclaimer(false);
        item.setGlassplateInsetsBottom(6);
        item.setGlassplateInsetsTop(7);
        item.setInternalID(internalId);
        item.setType(MenuItemController.TYPE_CHECKBOX);
        item.setWidgetID(1);

        registerScreenViewPublic(screen, MODEL_WIRED_REMINDER_ONLY, item);
        List children = menu.getChildren();
        int last = -1;
        for (int i = 0; i < children.size(); i++) {
            if (children.get(i) instanceof MenuItemController) last = i;
        }
        menu.addWithPosition(item, last + 1);
        return true;
    }

    private static de.esolutions.hmi.widgets.audi.base.eal.IWrappedFont[] findRowFonts(
            AbstractScreenWidget screen, int modelId) {
        HMIView[] views = screen.findViews(modelId);
        if (views == null || views.length == 0 || !(views[0] instanceof MenuItemController)) return null;
        MenuItemController mi = (MenuItemController) views[0];
        if (mi.getRenderer() instanceof AbstractRendererHigh) {
            return ((AbstractRendererHigh) mi.getRenderer()).getFonts();
        }
        return null;
    }

    public static void registerScreenViewPublic(AbstractScreenWidget screen, int modelId, HMIView item) {
        int[] ids = screen.getViewIDs();
        if (ids == null) ids = new int[0];
        for (int k = 0; k < ids.length; k++) {
            if (ids[k] == modelId) {
                HMIView[][] existing = new HMIView[ids.length][];
                for (int m = 0; m < ids.length; m++) {
                    existing[m] = (m == k) ? new HMIView[]{item} : screen.findViews(ids[m]);
                }
                screen.setViews(ids, existing);
                return;
            }
        }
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

    private static final class DolbyCheckboxMenuItem extends MenuItemController {
        private boolean dolbyBadgeAttached;

        protected void autoSetup() {
            super.autoSetup();
            if (!dolbyBadgeAttached) {
                dolbyBadgeAttached = DolbyAtmosIcon.attachCheckboxRightBadge(this);
            }
        }
    }
}
