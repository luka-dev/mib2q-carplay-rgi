/*
 * Per-source and per-format Sound Processing profile manager.
 *
 * Profiles:
 *   0 = General      (Radio, Media, SD, USB, BT, DVD, TV, AUX, and CarPlay disconnected)
 *   1 = CarPlay 2.0  (CarPlay stereo: Spotify, YouTube, Apple Music 2.0, folded stereo)
 *   2 = CarPlay 5.1  (CarPlay discrete 5.1 multichannel)
 *   3 = CarPlay 5.1.2 (CarPlay native Dolby Atmos 5.1.2; only on external_512 amp)
 *
 * Key invariants:
 *   1. Any non-CarPlay audio source or CarPlay disconnect immediately falls back to General.
 *   2. Inside CarPlay, switching between 2.0 / 5.1 / 5.1.2 NEVER toggles SurroundOnOff (PosX=3)
 *      when avoidable, eliminating the amplifier's ~1 s DSP-bank mute dropout between tracks;
 *      Symphoria Surround is silenced seamlessly via Surround Level = min and height via 3D Mode.
 *   3. Mutual exclusion on CarPlay 2.0:
 *      - When ML UpMix != Off, amplifier Surround Level is forced to min (no double upmix).
 *      - On external_512, ML Height is active only when UpMix != Off; UpMix = Off keeps pure 2.0.
 *      - On external (stock 5.1), 3D Effect (Symphoria 3D) stays available in both states.
 *   4. On CarPlay 5.1.2, amplifier Surround Level is always min and 3D Mode is locked to
 *      HEIGHT_LOW (0 dB unity TFL/TFR gain); hook DSP provides Height bass management (<450 Hz
 *      -> L/R) plus per-profile Centre and Rear trims (-3 / 0 / +3 dB) across 2.0 / 5.1 / 5.1.2.
 *
 * Java 1.4 / Foundation 1.1 compatible.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.tone;

import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.framework.Log;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.event.EventDispatcher;
import de.audi.atip.hmi.event.RunnableEvent;
import de.audi.atip.storage.IStorageAccess;
import de.audi.tghu.storage.FlushValuesDict;
import java.util.ArrayList;
import java.util.List;
import java.util.Timer;
import java.util.TimerTask;

public final class SoundProcessingProfiles {
    private static final String TAG = "SoundProfiles";
    private static final int NAMESPACE = 1009;

    /* Persistence keys (namespace 1009, registered in FlushValuesDict). */
    private static final int KEY_GEN_SURROUND  = 1028; /* stored = raw + SURROUND_BIAS; 0 = unset */
    private static final int KEY_GEN_THREE_D   = 1029; /* stored = val + 1 (1..4); 0 = unset */
    private static final int KEY_CP20_SURROUND = 1030; /* stored = raw + SURROUND_BIAS; 0 = unset (min) */
    private static final int KEY_CP20_HEIGHT   = 1031; /* stored = val + 1 (1..4); 0 = unset */
    private static final int KEY_CP51_SURROUND = 1032; /* stored = raw + SURROUND_BIAS; 0 = unset (min) */
    private static final int KEY_CP51_HEIGHT   = 1033; /* stored = val + 1 (1..4); 0 = unset */
    private static final int KEY_CP512_HEIGHT  = 1034; /* retired: 5.1.2 amp height locked to 0 dB */
    /* 1035 belongs to CarPlaySettingsUi.KEY_DEST_SHARING. */
    private static final int KEY_CP512_HBM     = 1036; /* stored = val + 1 (1=off, 2=on); 0 = unset (on) */
    private static final int KEY_CP20_CENTRE   = 1037; /* stored = choice + 1 (1..3); 0 = unset (1 = 0 dB) */
    private static final int KEY_CP20_REAR     = 1038; /* stored = choice + 1 (1..3); 0 = unset (1 = 0 dB) */
    private static final int KEY_CP51_CENTRE   = 1039; /* stored = choice + 1 (1..3); 0 = unset (1 = 0 dB) */
    private static final int KEY_CP51_REAR     = 1040; /* stored = choice + 1 (1..3); 0 = unset (1 = 0 dB) */
    private static final int KEY_CP512_CENTRE  = 1041; /* stored = choice + 1 (1..3); 0 = unset (1 = 0 dB) */
    private static final int KEY_CP512_REAR    = 1042; /* stored = choice + 1 (1..3); 0 = unset (1 = 0 dB) */
    /* 1043 and 1044 belong to CarPlaySettingsUi. 0 = unset (on), 1 = off, 2 = on. */
    private static final int KEY_CP51_CM       = 1045;
    private static final int KEY_CP512_CM      = 1046;
    private static final int SURROUND_BIAS     = 100;
    private static final int UNSET             = Integer.MIN_VALUE;

    /* Centre / Rear trim choices (combo box indices 0..2 -> -3 / 0 / +3 dB) */
    public static final int TRIM_MINUS_3 = 0;
    public static final int TRIM_ZERO    = 1;
    public static final int TRIM_PLUS_3  = 2;

    /* Profile IDs */
    public static final int PROFILE_GENERAL   = 0;
    public static final int PROFILE_CP_2_0    = 1;
    public static final int PROFILE_CP_5_1    = 2;
    public static final int PROFILE_CP_5_1_2  = 3;

    /* Hook EVT_AUDIO_FORMAT codes (mirror hook/audio/audio_hook.h SPA_BUS_FMT_*) */
    public static final int FMT_NONE   = 0;
    public static final int FMT_2_0    = 1;
    public static final int FMT_5_1    = 2;
    public static final int FMT_5_1_2  = 3;

    /* 3D / Height indices (matching stock ThreeDMode ChoiceModel 0..3) */
    public static final int HEIGHT_OFF  = 0;
    public static final int HEIGHT_LOW  = 1;
    public static final int HEIGHT_MED  = 2;
    public static final int HEIGHT_HIGH = 3;

    /* Delay for one follow-up reconcile after a source switch (lets DSISound switch activeEntConn). */
    private static final long SOURCE_RECONCILE_DELAY_MS = 350L;
    private static final long SURROUND_INFLIGHT_WINDOW_MS = 300L;
    private static final long RECONCILE_WINDOW_MS = 1500L;
    private static final int MAX_AMP_RESENDS = 2;
    private static final int KEY_SOUND_PROCESSING = 1008;

    public interface UiListener {
        void onProfilesStateChanged();
    }

    public interface AudioFormatListener {
        void onAudioFormatChanged(int fmt);
    }

    private static final Object LOCK = new Object();
    private static boolean storageRegistered;
    private static boolean loaded;
    private static boolean busRegistered;
    private static volatile IFrameworkAccess fw;
    private static volatile UiListener uiListener;
    private static volatile AudioFormatListener primaryAudioFormatListener;
    private static final List extraAudioFormatListeners = new ArrayList();
    private static volatile boolean drawerDolbyLogoActive;

    /* Amplifier surround range (updated live when stock SurroundRange reports setLimits). */
    private static int surroundMin = 0;
    private static int surroundMax = 9;
    private static boolean surroundLimitsKnown;

    /* Last values observed from the amplifier (HMI models). */
    private static int ampSurroundOn = 1;
    private static boolean ampSurroundOnKnown;
    private static int ampSurroundLevel = 0;
    private static boolean ampSurroundLevelKnown;
    private static int ampThreeD = 0;
    private static boolean ampThreeDKnown;
    /* Set once a CarPlay profile actively modifies amp Surround/3D so CarPlay's values
     * can never poison an unset General profile on return to Radio/Media. */
    private static boolean carPlayModifiedSurround;
    private static boolean carPlayModifiedThreeD;

    /* Live source / format state. */
    private static boolean carPlayConnected;
    private static boolean carPlayAudioFocus;
    private static int activeHookFormat = FMT_NONE;
    private static int lastCarPlayFormat = FMT_2_0;
    private static int activeProfile = PROFILE_GENERAL;

    /* Stored profile settings (UNSET means not yet explicitly stored -> default/capture). */
    private static int generalSoundProc = 1;
    private static int generalSurround = UNSET;
    private static int generalThreeD = UNSET;
    private static int cp20Surround = UNSET;
    private static int cp20Height = UNSET;
    private static int cp51Surround = UNSET;
    private static int cp51Height = UNSET;
    private static int cp512Height = UNSET;
    private static int cp512HeightBassMgmt = UNSET;
    private static int cp51CentreMgmt = 1;
    private static int cp512CentreMgmt = 1;
    private static int cp20Centre = UNSET;
    private static int cp20Rear = UNSET;
    private static int cp51Centre = UNSET;
    private static int cp51Rear = UNSET;
    private static int cp512Centre = UNSET;
    private static int cp512Rear = UNSET;

    /* Desired hardware state + bounded reconcile window. */
    private static boolean haveDesired;
    private static boolean desiredSurroundOn = true;
    private static int desiredSurroundLevel = 0;
    private static int desiredThreeD = 0;
    /* In-flight commands sent to MOST (separate from MOST-confirmed amp* telemetry). */
    private static boolean sentSurroundOn = true;
    private static boolean sentSurroundOnWhenUnknown;
    private static long surroundOnCmdSentAtMs;
    private static int pendingSurroundTarget = UNSET;
    private static long surroundCmdSentAtMs;
    private static int sentThreeD = UNSET;
    private static long threeDCmdSentAtMs;
    private static long reconcileUntilMs;
    private static int reconcileResendsLeft;
    private static volatile boolean applyingToAmp;
    private static Timer reconcileTimer;
    private static TimerTask pendingReconcileTask;

    private SoundProcessingProfiles() {}

    /** Reset all static state for headless unit tests. */
    public static void resetForTest() {
        synchronized (LOCK) {
            storageRegistered = false;
            loaded = false;
            busRegistered = false;
            fw = null;
            uiListener = null;
            primaryAudioFormatListener = null;
            extraAudioFormatListeners.clear();
            drawerDolbyLogoActive = false;
            surroundMin = 0;
            surroundMax = 9;
            surroundLimitsKnown = false;
            ampSurroundOn = 1;
            ampSurroundOnKnown = false;
            ampSurroundLevel = 0;
            ampSurroundLevelKnown = false;
            ampThreeD = 0;
            ampThreeDKnown = false;
            carPlayModifiedSurround = false;
            carPlayModifiedThreeD = false;
            carPlayConnected = false;
            carPlayAudioFocus = false;
            activeHookFormat = FMT_NONE;
            lastCarPlayFormat = FMT_2_0;
            activeProfile = PROFILE_GENERAL;
            generalSoundProc = 1;
            generalSurround = UNSET;
            generalThreeD = UNSET;
            cp20Surround = UNSET;
            cp20Height = UNSET;
            cp51Surround = UNSET;
            cp51Height = UNSET;
            cp512Height = UNSET;
            cp512HeightBassMgmt = UNSET;
            cp51CentreMgmt = cp512CentreMgmt = 1;
            cp20Centre = UNSET;
            cp20Rear = UNSET;
            cp51Centre = UNSET;
            cp51Rear = UNSET;
            cp512Centre = UNSET;
            cp512Rear = UNSET;
            haveDesired = false;
            desiredSurroundOn = true;
            desiredSurroundLevel = 0;
            desiredThreeD = 0;
            sentSurroundOn = true;
            sentSurroundOnWhenUnknown = false;
            surroundOnCmdSentAtMs = 0L;
            pendingSurroundTarget = UNSET;
            surroundCmdSentAtMs = 0L;
            sentThreeD = UNSET;
            threeDCmdSentAtMs = 0L;
            reconcileUntilMs = 0L;
            reconcileResendsLeft = 0;
            applyingToAmp = false;
            cancelReconcileTaskLocked();
        }
    }

    public static void setFramework(IFrameworkAccess framework) {
        if (framework == null) return;
        boolean needInit;
        synchronized (LOCK) {
            fw = framework;
            needInit = !loaded;
        }
        if (needInit) {
            loadFromStorage();
        }
        ensureBusRegistered();
    }

    public static void setUiListener(UiListener listener) {
        uiListener = listener;
    }

    public static void setAudioFormatListener(AudioFormatListener listener) {
        primaryAudioFormatListener = listener;
    }

    public static void addAudioFormatListener(AudioFormatListener listener) {
        if (listener == null) return;
        synchronized (LOCK) {
            if (!extraAudioFormatListeners.contains(listener)) {
                extraAudioFormatListeners.add(listener);
            }
        }
    }

    public static void removeAudioFormatListener(AudioFormatListener listener) {
        if (listener == null) return;
        synchronized (LOCK) {
            extraAudioFormatListeners.remove(listener);
        }
    }

    public static void setDrawerDolbyLogoActive(boolean active) {
        boolean changed;
        int curFmt;
        synchronized (LOCK) {
            changed = (drawerDolbyLogoActive != active);
            drawerDolbyLogoActive = active;
            curFmt = carPlayConnected ? activeHookFormat : FMT_NONE;
        }
        if (changed && curFmt != FMT_NONE) {
            notifyAudioFormatListener(curFmt);
        }
    }

    public static boolean isDrawerDolbyLogoActive() {
        return drawerDolbyLogoActive;
    }

    public static int getActiveHookFormat() {
        synchronized (LOCK) {
            return carPlayConnected ? activeHookFormat : FMT_NONE;
        }
    }

    public static String formatAudioBadge() {
        int fmt = getActiveHookFormat();
        if (fmt == FMT_NONE) return "";
        if (drawerDolbyLogoActive) {
            try {
                if (DolbyAtmosIcon.hasIconForFormat(fmt)) {
                    return "";
                }
            } catch (Throwable ignored) {}
        }
        if (fmt == FMT_5_1_2) return "[5.1.2] ";
        if (fmt == FMT_5_1) return "[5.1] ";
        if (fmt == FMT_2_0) return "[2.0] ";
        return "";
    }

    public static boolean isApplyingToAmp() {
        return applyingToAmp;
    }

    public static boolean isAmp512() {
        return CarPlaySettingsUi.isAmp512();
    }

    public static int getActiveProfile() {
        synchronized (LOCK) {
            return activeProfile;
        }
    }

    public static int getSurroundMin() {
        synchronized (LOCK) { return surroundMin; }
    }

    public static int getSurroundMax() {
        synchronized (LOCK) { return surroundMax; }
    }

    public static int getSurroundStepCount() {
        synchronized (LOCK) {
            int count = surroundMax - surroundMin + 1;
            return count > 0 ? count : 1;
        }
    }

    public static int surroundValueToIndex(int raw) {
        synchronized (LOCK) {
            int clamped = clamp(raw, surroundMin, surroundMax);
            return clamped - surroundMin;
        }
    }

    public static int surroundIndexToValue(int index) {
        synchronized (LOCK) {
            return clamp(surroundMin + index, surroundMin, surroundMax);
        }
    }

    /* ---- Storage ---- */

    private static void registerStorageKeys() {
        if (storageRegistered) return;
        storageRegistered = true;
        int[] keys = new int[]{
            KEY_GEN_SURROUND, KEY_GEN_THREE_D,
            KEY_CP20_SURROUND, KEY_CP20_HEIGHT,
            KEY_CP51_SURROUND, KEY_CP51_HEIGHT,
            KEY_CP512_HEIGHT, KEY_CP512_HBM,
            KEY_CP20_CENTRE, KEY_CP20_REAR,
            KEY_CP51_CENTRE, KEY_CP51_REAR,
            KEY_CP512_CENTRE, KEY_CP512_REAR,
            KEY_CP51_CM, KEY_CP512_CM
        };
        for (int i = 0; i < keys.length; i++) {
            try { FlushValuesDict.register(NAMESPACE, keys[i]); }
            catch (Throwable ignored) {}
        }
    }

    private static IStorageAccess storage() {
        IFrameworkAccess f = fw;
        if (f == null) f = CarPlaySettingsUi.getFramework();
        if (f == null) return null;
        try { return f.getStorageMgr(); }
        catch (Throwable t) { return null; }
    }

    private static int readInt(IStorageAccess st, int key, int defVal) {
        if (st == null) return defVal;
        try { return st.getInt(NAMESPACE, key, defVal); }
        catch (Throwable t) { return defVal; }
    }

    private static void writeInt(int key, int val) {
        registerStorageKeys();
        IStorageAccess st = storage();
        if (st == null) return;
        try { st.setInt(NAMESPACE, key, val); }
        catch (Throwable t) { Log.w(TAG, "store key " + key + " failed: " + t); }
    }

    public static void loadFromStorage() {
        registerStorageKeys();
        IStorageAccess st = storage();
        /* Read key 1008 directly from Tone's storage access because Tone Activator
         * often calls loadFromStorage() before CarPlaySettingsUi.boot() sets its fw. */
        int sp = (st != null) ? readInt(st, KEY_SOUND_PROCESSING, 1)
                              : CarPlaySettingsUi.storedSoundProcessing();
        int gs = readInt(st, KEY_GEN_SURROUND, 0);
        int g3 = readInt(st, KEY_GEN_THREE_D, 0);
        int c20s = readInt(st, KEY_CP20_SURROUND, 0);
        int c20h = readInt(st, KEY_CP20_HEIGHT, 0);
        int c51s = readInt(st, KEY_CP51_SURROUND, 0);
        int c51h = readInt(st, KEY_CP51_HEIGHT, 0);
        int c512h = readInt(st, KEY_CP512_HEIGHT, 0);
        int c512bm = readInt(st, KEY_CP512_HBM, 0);
        int cm51 = readInt(st, KEY_CP51_CM, 0);
        int cm512 = readInt(st, KEY_CP512_CM, 0);
        int c20c = readInt(st, KEY_CP20_CENTRE, 0);
        int c20r = readInt(st, KEY_CP20_REAR, 0);
        int c51c = readInt(st, KEY_CP51_CENTRE, 0);
        int c51r = readInt(st, KEY_CP51_REAR, 0);
        int c512c = readInt(st, KEY_CP512_CENTRE, 0);
        int c512r = readInt(st, KEY_CP512_REAR, 0);
        synchronized (LOCK) {
            generalSoundProc = (sp == 0) ? 0 : 1;
            generalSurround = (gs != 0) ? (gs - SURROUND_BIAS) : UNSET;
            generalThreeD = (g3 >= 1 && g3 <= 4) ? (g3 - 1) : UNSET;
            cp20Surround = (c20s != 0) ? (c20s - SURROUND_BIAS) : UNSET;
            cp20Height = (c20h >= 1 && c20h <= 4) ? (c20h - 1) : UNSET;
            cp51Surround = (c51s != 0) ? (c51s - SURROUND_BIAS) : UNSET;
            cp51Height = (c51h >= 1 && c51h <= 4) ? (c51h - 1) : UNSET;
            cp512Height = (c512h >= 1 && c512h <= 4) ? (c512h - 1) : UNSET;
            cp512HeightBassMgmt = (c512bm == 1 || c512bm == 2) ? (c512bm - 1) : UNSET;
            cp51CentreMgmt = cm51 == 1 ? 0 : 1;
            cp512CentreMgmt = cm512 == 1 ? 0 : 1;
            cp20Centre = (c20c >= 1 && c20c <= 3) ? (c20c - 1) : UNSET;
            cp20Rear = (c20r >= 1 && c20r <= 3) ? (c20r - 1) : UNSET;
            cp51Centre = (c51c >= 1 && c51c <= 3) ? (c51c - 1) : UNSET;
            cp51Rear = (c51r >= 1 && c51r <= 3) ? (c51r - 1) : UNSET;
            cp512Centre = (c512c >= 1 && c512c <= 3) ? (c512c - 1) : UNSET;
            cp512Rear = (c512r >= 1 && c512r <= 3) ? (c512r - 1) : UNSET;
            loaded = true;
        }
        sendAudioHeightCfgToHook();
    }

    public static void ensureBusRegistered() {
        synchronized (LOCK) {
            if (busRegistered) return;
            busRegistered = true;
        }
        try {
            CarplayBus.getInstance().on(CarplayBus.EVT_AUDIO_FORMAT, new CarplayBus.Listener() {
                public void onFrame(int type, int flags, byte[] payload, int len) {
                    if (payload == null || len < 1) return;
                    onHookAudioFormat(payload[0] & 0xFF);
                }
            });
        } catch (Throwable t) {
            Log.w(TAG, "register EVT_AUDIO_FORMAT failed: " + t);
        }
        sendAudioHeightCfgToHook();
    }

    /* ---- Profile getters (with clean hardware-aware defaults) ---- */

    public static int getGeneralSoundProcessing() {
        synchronized (LOCK) { return generalSoundProc; }
    }

    public static int getGeneralSurround() {
        synchronized (LOCK) {
            if (generalSurround != UNSET) return clamp(generalSurround, surroundMin, surroundMax);
            if (!carPlayModifiedSurround && ampSurroundLevelKnown) return clamp(ampSurroundLevel, surroundMin, surroundMax);
            return surroundMin;
        }
    }

    public static int getGeneralThreeD() {
        synchronized (LOCK) {
            if (generalThreeD != UNSET) return clamp(generalThreeD, HEIGHT_OFF, HEIGHT_HIGH);
            if (!carPlayModifiedThreeD && ampThreeDKnown) return clamp(ampThreeD, HEIGHT_OFF, HEIGHT_HIGH);
            return HEIGHT_OFF;
        }
    }

    public static int getCp20Upmix() {
        return CarPlaySettingsUi.currentLevel();
    }

    public static int getCp20Surround() {
        synchronized (LOCK) {
            if (cp20Surround != UNSET) return clamp(cp20Surround, surroundMin, surroundMax);
            return surroundMin;
        }
    }

    public static int getCp20Height() {
        synchronized (LOCK) {
            if (cp20Height != UNSET) return clamp(cp20Height, HEIGHT_OFF, HEIGHT_HIGH);
            return isAmp512() ? HEIGHT_LOW : HEIGHT_OFF;
        }
    }

    public static int getCp51Surround() {
        synchronized (LOCK) {
            if (cp51Surround != UNSET) return clamp(cp51Surround, surroundMin, surroundMax);
            return surroundMin;
        }
    }

    public static int getCp51Height() {
        synchronized (LOCK) {
            if (cp51Height != UNSET) return clamp(cp51Height, HEIGHT_OFF, HEIGHT_HIGH);
            return isAmp512() ? HEIGHT_LOW : HEIGHT_OFF;
        }
    }

    public static int getCp512Height() {
        return HEIGHT_LOW;
    }

    public static int getCp512HeightBassMgmt() {
        synchronized (LOCK) {
            if (cp512HeightBassMgmt != UNSET) return cp512HeightBassMgmt != 0 ? 1 : 0;
            return 1;
        }
    }

    public static int getCentreManagement(boolean native512) {
        synchronized (LOCK) { return native512 ? cp512CentreMgmt : cp51CentreMgmt; }
    }

    public static void setCentreManagement(boolean native512, int enable) {
        int v = enable != 0 ? 1 : 0;
        synchronized (LOCK) {
            if (native512) cp512CentreMgmt = v;
            else cp51CentreMgmt = v;
        }
        writeInt(native512 ? KEY_CP512_CM : KEY_CP51_CM, v + 1);
        sendAudioHeightCfgToHook();
        notifyUi();
    }

    public static int getCp20Centre() {
        synchronized (LOCK) {
            return (cp20Centre != UNSET) ? clamp(cp20Centre, TRIM_MINUS_3, TRIM_PLUS_3) : TRIM_ZERO;
        }
    }

    public static int getCp20Rear() {
        synchronized (LOCK) {
            return (cp20Rear != UNSET) ? clamp(cp20Rear, TRIM_MINUS_3, TRIM_PLUS_3) : TRIM_ZERO;
        }
    }

    public static int getCp51Centre() {
        synchronized (LOCK) {
            return (cp51Centre != UNSET) ? clamp(cp51Centre, TRIM_MINUS_3, TRIM_PLUS_3) : TRIM_ZERO;
        }
    }

    public static int getCp51Rear() {
        synchronized (LOCK) {
            return (cp51Rear != UNSET) ? clamp(cp51Rear, TRIM_MINUS_3, TRIM_PLUS_3) : TRIM_ZERO;
        }
    }

    public static int getCp512Centre() {
        synchronized (LOCK) {
            return (cp512Centre != UNSET) ? clamp(cp512Centre, TRIM_MINUS_3, TRIM_PLUS_3) : TRIM_ZERO;
        }
    }

    public static int getCp512Rear() {
        synchronized (LOCK) {
            return (cp512Rear != UNSET) ? clamp(cp512Rear, TRIM_MINUS_3, TRIM_PLUS_3) : TRIM_ZERO;
        }
    }

    public static int trimChoiceToDb(int choice) {
        if (choice <= TRIM_MINUS_3) return -3;
        if (choice >= TRIM_PLUS_3) return 3;
        return 0;
    }

    /* ---- Profile setters (called from UI on HMI thread) ---- */

    public static void setGeneralSoundProcessing(int enable) {
        int v = (enable != 0) ? 1 : 0;
        synchronized (LOCK) { generalSoundProc = v; }
        CarPlaySettingsUi.storeSoundProcessing(v);
        Log.i(TAG, "General Sound processing=" + v);
        applyActiveProfile(false);
        notifyUi();
    }

    public static void setGeneralSurround(int rawLevel) {
        int clamped;
        synchronized (LOCK) {
            clamped = clamp(rawLevel, surroundMin, surroundMax);
            generalSurround = clamped;
        }
        writeInt(KEY_GEN_SURROUND, clamped + SURROUND_BIAS);
        Log.i(TAG, "General Surround=" + clamped);
        applyActiveProfile(false);
        notifyUi();
    }

    public static void setGeneralThreeD(int mode) {
        int clamped = clamp(mode, HEIGHT_OFF, HEIGHT_HIGH);
        synchronized (LOCK) { generalThreeD = clamped; }
        writeInt(KEY_GEN_THREE_D, clamped + 1);
        Log.i(TAG, "General 3D=" + clamped);
        applyActiveProfile(false);
        notifyUi();
    }

    public static void setCp20Upmix(int level) {
        CarPlaySettingsUi.select(level);
    }

    public static void onUpmixChangedExternally(int level) {
        sendAudioHeightCfgToHook();
        applyActiveProfile(false);
        notifyUi();
    }

    /** Called by SoundControlUi when MODEL_SURROUND.itemSelected runs directly (legacy click / boot restore). */
    static void syncGeneralSoundProcessingFromLegacy(int on) {
        int v = (on != 0) ? 1 : 0;
        synchronized (LOCK) {
            generalSoundProc = v;
            if (activeProfile == PROFILE_GENERAL && haveDesired) {
                desiredSurroundOn = (v != 0);
            }
        }
        notifyUi();
    }

    /** Neutralize stock ThreeDMode slot-13 TM-connect reset whenever CarPlay or a non-Off desired 3D is active. */
    static boolean shouldSuppressThreeDResetOnConnect() {
        synchronized (LOCK) {
            return carPlayConnected || carPlayAudioFocus || (haveDesired && desiredThreeD > HEIGHT_OFF);
        }
    }

    public static void setCp20Surround(int rawLevel) {
        int clamped;
        synchronized (LOCK) {
            clamped = clamp(rawLevel, surroundMin, surroundMax);
            cp20Surround = clamped;
        }
        writeInt(KEY_CP20_SURROUND, clamped + SURROUND_BIAS);
        Log.i(TAG, "CarPlay 2.0 Surround=" + clamped);
        applyActiveProfile(false);
        notifyUi();
    }

    public static void setCp20Height(int mode) {
        int clamped = clamp(mode, HEIGHT_OFF, HEIGHT_HIGH);
        synchronized (LOCK) { cp20Height = clamped; }
        writeInt(KEY_CP20_HEIGHT, clamped + 1);
        Log.i(TAG, "CarPlay 2.0 Height=" + clamped);
        sendAudioHeightCfgToHook();
        applyActiveProfile(false);
        notifyUi();
    }

    public static void setCp51Surround(int rawLevel) {
        int clamped;
        synchronized (LOCK) {
            clamped = clamp(rawLevel, surroundMin, surroundMax);
            cp51Surround = clamped;
        }
        writeInt(KEY_CP51_SURROUND, clamped + SURROUND_BIAS);
        Log.i(TAG, "CarPlay 5.1 Surround=" + clamped);
        applyActiveProfile(false);
        notifyUi();
    }

    public static void setCp51Height(int mode) {
        int clamped = clamp(mode, HEIGHT_OFF, HEIGHT_HIGH);
        synchronized (LOCK) { cp51Height = clamped; }
        writeInt(KEY_CP51_HEIGHT, clamped + 1);
        Log.i(TAG, "CarPlay 5.1 Height=" + clamped);
        sendAudioHeightCfgToHook();
        applyActiveProfile(false);
        notifyUi();
    }

    public static void setCp512Height(int mode) {
        /* 5.1.2 amplifier height trim is locked to HEIGHT_LOW (0 dB); keep API as no-op for compatibility. */
        applyActiveProfile(false);
        notifyUi();
    }

    public static void setCp512HeightBassMgmt(int enable) {
        int v = (enable != 0) ? 1 : 0;
        synchronized (LOCK) { cp512HeightBassMgmt = v; }
        writeInt(KEY_CP512_HBM, v + 1);
        Log.i(TAG, "CarPlay 5.1.2 Height bass mgmt=" + v);
        sendAudioHeightCfgToHook();
        notifyUi();
    }

    public static void setCp20Centre(int choice) {
        int c = clamp(choice, TRIM_MINUS_3, TRIM_PLUS_3);
        synchronized (LOCK) { cp20Centre = c; }
        writeInt(KEY_CP20_CENTRE, c + 1);
        Log.i(TAG, "CarPlay 2.0 Centre=" + trimChoiceToDb(c) + " dB");
        sendAudioHeightCfgToHook();
        notifyUi();
    }

    public static void setCp20Rear(int choice) {
        int c = clamp(choice, TRIM_MINUS_3, TRIM_PLUS_3);
        synchronized (LOCK) { cp20Rear = c; }
        writeInt(KEY_CP20_REAR, c + 1);
        Log.i(TAG, "CarPlay 2.0 Rear=" + trimChoiceToDb(c) + " dB");
        sendAudioHeightCfgToHook();
        notifyUi();
    }

    public static void setCp51Centre(int choice) {
        int c = clamp(choice, TRIM_MINUS_3, TRIM_PLUS_3);
        synchronized (LOCK) { cp51Centre = c; }
        writeInt(KEY_CP51_CENTRE, c + 1);
        Log.i(TAG, "CarPlay 5.1 Centre=" + trimChoiceToDb(c) + " dB");
        sendAudioHeightCfgToHook();
        notifyUi();
    }

    public static void setCp51Rear(int choice) {
        int c = clamp(choice, TRIM_MINUS_3, TRIM_PLUS_3);
        synchronized (LOCK) { cp51Rear = c; }
        writeInt(KEY_CP51_REAR, c + 1);
        Log.i(TAG, "CarPlay 5.1 Rear=" + trimChoiceToDb(c) + " dB");
        sendAudioHeightCfgToHook();
        notifyUi();
    }

    public static void setCp512Centre(int choice) {
        int c = clamp(choice, TRIM_MINUS_3, TRIM_PLUS_3);
        synchronized (LOCK) { cp512Centre = c; }
        writeInt(KEY_CP512_CENTRE, c + 1);
        Log.i(TAG, "CarPlay 5.1.2 Centre=" + trimChoiceToDb(c) + " dB");
        sendAudioHeightCfgToHook();
        notifyUi();
    }

    public static void setCp512Rear(int choice) {
        int c = clamp(choice, TRIM_MINUS_3, TRIM_PLUS_3);
        synchronized (LOCK) { cp512Rear = c; }
        writeInt(KEY_CP512_REAR, c + 1);
        Log.i(TAG, "CarPlay 5.1.2 Rear=" + trimChoiceToDb(c) + " dB");
        sendAudioHeightCfgToHook();
        notifyUi();
    }

    public static void onAudioFormatPolicyChanged() {
        sendAudioHeightCfgToHook();
        applyActiveProfile(false);
        notifyUi();
    }

    /** Push sticky 11-byte CMD_AUDIO_CFG [h20, h51, hbm512, c20, r20, c51, r51, c512, r512, cm51, cm512] to libcarplay_hook.so. */
    public static void sendAudioHeightCfgToHook() {
        boolean amp512 = isAmp512();
        int upmix = getCp20Upmix();
        int h20 = (amp512 && upmix != CarPlaySettingsUi.LEVEL_OFF && getCp20Height() > HEIGHT_OFF) ? 1 : 0;
        int h51 = (amp512 && getCp51Height() > HEIGHT_OFF) ? 1 : 0;
        int hbm512 = getCp512HeightBassMgmt();
        int c20 = (upmix != CarPlaySettingsUi.LEVEL_OFF) ? trimChoiceToDb(getCp20Centre()) : 0;
        int r20 = (upmix != CarPlaySettingsUi.LEVEL_OFF) ? trimChoiceToDb(getCp20Rear()) : 0;
        int c51 = trimChoiceToDb(getCp51Centre());
        int r51 = trimChoiceToDb(getCp51Rear());
        int c512 = trimChoiceToDb(getCp512Centre());
        int r512 = trimChoiceToDb(getCp512Rear());
        try {
            CarplayBus.getInstance().sendStickyBinary(
                CarplayBus.CMD_AUDIO_CFG,
                new byte[]{
                    (byte) h20, (byte) h51, (byte) hbm512,
                    (byte) c20, (byte) r20,
                    (byte) c51, (byte) r51,
                    (byte) c512, (byte) r512,
                    (byte) (amp512 ? getCentreManagement(false) : 0),
                    (byte) (amp512 ? getCentreManagement(true) : 0)
                });
        } catch (Throwable t) {
            Log.w(TAG, "CMD_AUDIO_CFG send failed: " + t);
        }
    }

    /* ---- Live source / format / disconnect events ---- */

    public static void onCarPlayConnected(boolean connected) {
        boolean changed;
        boolean formatCleared = false;
        synchronized (LOCK) {
            changed = (carPlayConnected != connected);
            carPlayConnected = connected;
            if (!connected) {
                /* Preserve carPlayAudioFocus across transient TMDevice INVALID -> ACTIVE
                 * bounces while focus 48 stays held; resolveProfileLocked() already
                 * returns PROFILE_GENERAL whenever !carPlayConnected. */
                if (activeHookFormat != FMT_NONE) {
                    formatCleared = true;
                }
                activeHookFormat = FMT_NONE;
                lastCarPlayFormat = FMT_2_0;
            }
        }
        if (changed) {
            Log.i(TAG, "CarPlay connected=" + connected);
            applyActiveProfile(!connected);
            notifyUi();
        }
        if (formatCleared) {
            notifyAudioFormatListener(FMT_NONE);
        }
    }

    /** Called immediately whenever entertainment audio focus changes (CarPlay vs Radio/Media/BT). */
    public static void onAudioFocusSourceChanged(boolean isCarPlay) {
        boolean changed;
        synchronized (LOCK) {
            changed = (carPlayAudioFocus != isCarPlay);
            carPlayAudioFocus = isCarPlay;
        }
        if (changed) {
            Log.i(TAG, "entertainment audio focus -> " + (isCarPlay ? "CarPlay" : "General (non-CarPlay)"));
            applyActiveProfile(true);
            notifyUi();
        }
    }

    /** Called when hook emits EVT_AUDIO_FORMAT (0=none, 1=2.0, 2=5.1, 3=5.1.2). */
    public static void onHookAudioFormat(int fmt) {
        if (fmt < FMT_NONE || fmt > FMT_5_1_2) return;
        boolean changed;
        synchronized (LOCK) {
            /* Ignore trailing non-empty hook format frames after CarPlay disconnect
             * so they cannot re-arm carPlayConnected or bleed into Android Auto / CarLife. */
            if (fmt != FMT_NONE && !carPlayConnected) {
                return;
            }
            changed = (activeHookFormat != fmt);
            activeHookFormat = fmt;
            if (fmt != FMT_NONE) {
                lastCarPlayFormat = fmt;
            }
        }
        if (changed) {
            Log.i(TAG, "hook audio format -> " + formatName(fmt));
            applyActiveProfile(false);
            notifyUi();
            notifyAudioFormatListener(fmt);
        }
    }

    private static void notifyAudioFormatListener(int fmt) {
        AudioFormatListener primary = primaryAudioFormatListener;
        AudioFormatListener[] extras = null;
        synchronized (LOCK) {
            if (!extraAudioFormatListeners.isEmpty()) {
                extras = new AudioFormatListener[extraAudioFormatListeners.size()];
                for (int i = 0; i < extras.length; i++) {
                    extras[i] = (AudioFormatListener) extraAudioFormatListeners.get(i);
                }
            }
        }
        if (primary != null) {
            try { primary.onAudioFormatChanged(fmt); }
            catch (Throwable ignored) {}
        }
        if (extras != null) {
            for (int i = 0; i < extras.length; i++) {
                if (extras[i] != null && extras[i] != primary) {
                    try { extras[i].onAudioFormatChanged(fmt); }
                    catch (Throwable ignored) {}
                }
            }
        }
    }

    /* ---- Amplifier telemetry callbacks (from SoundControlUi.Bank) ---- */

    static void onAmpSurroundOnReported(int value) {
        boolean needReconcile = false;
        boolean shouldLog;
        int logProfile;
        boolean logHaveDesired;
        boolean logWantOn;
        int v = (value != 0) ? 1 : 0;
        long now = System.currentTimeMillis();
        synchronized (LOCK) {
            shouldLog = !ampSurroundOnKnown || ampSurroundOn != v;
            ampSurroundOn = v;
            ampSurroundOnKnown = true;
            sentSurroundOnWhenUnknown = false;
            logProfile = activeProfile;
            logHaveDesired = haveDesired;
            logWantOn = desiredSurroundOn;
            if ((v != 0) == sentSurroundOn) {
                surroundOnCmdSentAtMs = 0L;
            }
            if (!applyingToAmp && haveDesired && reconcileResendsLeft > 0
                    && now < reconcileUntilMs
                    && ((v != 0) != desiredSurroundOn)) {
                if ((now - surroundOnCmdSentAtMs) >= SURROUND_INFLIGHT_WINDOW_MS) {
                    reconcileResendsLeft--;
                    needReconcile = true;
                } else {
                    scheduleFollowUpReconcileLocked();
                }
            }
        }
        if (shouldLog) {
            Log.i(TAG, "amp DSP reported=" + (v != 0 ? "on" : "off")
                + " (profile=" + profileName(logProfile)
                + " desired=" + (logHaveDesired ? (logWantOn ? "on" : "off") : "unset") + ")");
        }
        if (needReconcile) {
            postApplyToAmp(true);
        }
    }

    static void onAmpSurroundLimitsReported(int min, int max) {
        /* Ignore AbstractSoundRange's synthetic (val-1..val+1) placeholder before real limits arrive. */
        if (max < min || (max - min) < 3) return;
        boolean changed;
        boolean needReapply = false;
        synchronized (LOCK) {
            changed = (!surroundLimitsKnown || surroundMin != min || surroundMax != max);
            surroundMin = min;
            surroundMax = max;
            surroundLimitsKnown = true;
            if (changed) {
                if (generalSurround != UNSET) generalSurround = clamp(generalSurround, min, max);
                if (cp20Surround != UNSET) cp20Surround = clamp(cp20Surround, min, max);
                if (cp51Surround != UNSET) cp51Surround = clamp(cp51Surround, min, max);
                needReapply = haveDesired || activeProfile != PROFILE_GENERAL;
            }
        }
        if (changed) {
            Log.i(TAG, "amplifier surround range: " + min + ".." + max);
            if (needReapply) {
                applyActiveProfile(false);
            }
            notifyUi();
        }
    }

    static void onAmpSurroundLevelReported(int value) {
        boolean needReconcile = false;
        boolean capturedGeneral = false;
        long now = System.currentTimeMillis();
        synchronized (LOCK) {
            ampSurroundLevel = value;
            ampSurroundLevelKnown = true;
            if (value == pendingSurroundTarget) {
                pendingSurroundTarget = UNSET;
                surroundCmdSentAtMs = 0L;
            }
            if (generalSurround == UNSET && activeProfile == PROFILE_GENERAL
                    && ampSurroundOn != 0 && !carPlayModifiedSurround) {
                /* Preserve raw negative bipolar values before real limits (-9..+9) arrive. */
                generalSurround = surroundLimitsKnown ? clamp(value, surroundMin, surroundMax) : value;
                capturedGeneral = true;
            }
            if (!applyingToAmp && haveDesired && desiredSurroundOn && desiredSurroundLevel != UNSET
                    && reconcileResendsLeft > 0
                    && now < reconcileUntilMs
                    && value != desiredSurroundLevel) {
                if ((now - surroundCmdSentAtMs) >= SURROUND_INFLIGHT_WINDOW_MS) {
                    reconcileResendsLeft--;
                    needReconcile = true;
                } else {
                    /* Rapid rotary turn in flight: wait for MOST replies to settle,
                     * then verify once via the follow-up reconcile instead of stacking deltas. */
                    scheduleFollowUpReconcileLocked();
                }
            }
        }
        if (capturedGeneral) {
            notifyUi();
        }
        if (needReconcile) {
            postApplyToAmp(true);
        }
    }

    static void onAmpThreeDReported(int value) {
        int clamped = clamp(value, HEIGHT_OFF, HEIGHT_HIGH);
        boolean needReconcile = false;
        boolean capturedGeneral = false;
        boolean shouldLog;
        int logProfile;
        int logDesired;
        long now = System.currentTimeMillis();
        synchronized (LOCK) {
            shouldLog = !ampThreeDKnown || ampThreeD != clamped;
            ampThreeD = clamped;
            ampThreeDKnown = true;
            logProfile = activeProfile;
            logDesired = haveDesired ? desiredThreeD : UNSET;
            if (clamped == sentThreeD) {
                sentThreeD = UNSET;
                threeDCmdSentAtMs = 0L;
            }
            if (generalThreeD == UNSET && activeProfile == PROFILE_GENERAL
                    && ampSurroundOn != 0 && !carPlayModifiedThreeD) {
                generalThreeD = clamped;
                capturedGeneral = true;
            }
            if (!applyingToAmp && haveDesired && desiredSurroundOn && desiredThreeD != UNSET
                    && reconcileResendsLeft > 0
                    && now < reconcileUntilMs
                    && clamped != desiredThreeD) {
                if ((now - threeDCmdSentAtMs) >= SURROUND_INFLIGHT_WINDOW_MS) {
                    reconcileResendsLeft--;
                    needReconcile = true;
                } else {
                    scheduleFollowUpReconcileLocked();
                }
            }
        }
        if (shouldLog) {
            Log.i(TAG, "amp 3D reported=" + clamped
                + " (profile=" + profileName(logProfile)
                + " desired=" + (logDesired != UNSET ? String.valueOf(logDesired) : "unset") + ")");
        }
        if (capturedGeneral) {
            notifyUi();
        }
        if (needReconcile) {
            postApplyToAmp(true);
        }
    }

    static void onAmpModelCreated() {
        boolean needApply;
        synchronized (LOCK) {
            needApply = haveDesired;
        }
        if (!needApply) return;
        /* Always post asynchronously so stock SurroundRange / ThreeDMode constructors
         * finish calling setRangeListener / setChoiceListener before we dispatch. */
        IFrameworkAccess f = fw;
        if (f == null) f = SoundControlUi.getFramework();
        if (f == null || f.getHMIService() == null) return;
        EventDispatcher d = f.getHMIService().getEventDispatcher();
        if (d == null) return;
        try {
            d.postEvent(new RunnableEvent(new Runnable() {
                public void run() {
                    applyDesiredOnHmiThread(true);
                }
            }));
        } catch (Throwable ignored) {}
    }

    static void onAmplifierReady() {
        boolean shouldApply;
        synchronized (LOCK) {
            int profile = resolveProfileLocked();
            /* On General boot with no saved Surround/3D override, leave boot-time DSP-off restore to
             * SoundControlUi.restoreSurround() and let the amp report its stock Surround/3D values. */
            shouldApply = (profile != PROFILE_GENERAL)
                || (generalSurround != UNSET)
                || (generalThreeD != UNSET);
        }
        if (shouldApply) {
            applyActiveProfile(true);
        }
    }

    /* ---- Profile resolution & seamless hardware application ---- */

    private static int resolveProfileLocked() {
        if (!carPlayAudioFocus || !carPlayConnected) {
            return PROFILE_GENERAL;
        }
        if (!CarPlaySettingsUi.isSpatialEnabled()) {
            return PROFILE_CP_2_0;
        }
        int fmt = (activeHookFormat != FMT_NONE) ? activeHookFormat : lastCarPlayFormat;
        if (fmt == FMT_5_1_2 && isAmp512()) {
            return PROFILE_CP_5_1_2;
        }
        if (fmt == FMT_5_1) {
            return PROFILE_CP_5_1;
        }
        return PROFILE_CP_2_0;
    }

    public static void applyActiveProfile(boolean scheduleFollowUp) {
        if (!SoundControlUi.surroundSupported()) return;
        boolean amp512 = isAmp512();
        boolean boseAmp = SoundControlUi.boseAudioPilotAmp();
        int upmix = getCp20Upmix();
        int profile;
        boolean wantOn;
        int wantSurround;
        int wantThreeD;
        boolean profileChanged;

        synchronized (LOCK) {
            profile = resolveProfileLocked();
            profileChanged = (profile != activeProfile);
            activeProfile = profile;

            if (profile != PROFILE_GENERAL) {
                /* Snapshot pre-CarPlay amplifier Surround/3D before CarPlay overrides them. */
                if (generalSurround == UNSET && !carPlayModifiedSurround && ampSurroundLevelKnown) {
                    generalSurround = surroundLimitsKnown
                        ? clamp(ampSurroundLevel, surroundMin, surroundMax) : ampSurroundLevel;
                }
                if (generalThreeD == UNSET && !carPlayModifiedThreeD && ampThreeDKnown) {
                    generalThreeD = clamp(ampThreeD, HEIGHT_OFF, HEIGHT_HIGH);
                }
            }

            if (profile == PROFILE_GENERAL) {
                wantOn = (generalSoundProc != 0);
                wantSurround = (generalSurround != UNSET)
                    ? clamp(generalSurround, surroundMin, surroundMax)
                    : (!carPlayModifiedSurround && ampSurroundLevelKnown
                        ? clamp(ampSurroundLevel, surroundMin, surroundMax) : UNSET);
                wantThreeD = (generalThreeD != UNSET)
                    ? clamp(generalThreeD, HEIGHT_OFF, HEIGHT_HIGH)
                    : (!carPlayModifiedThreeD && ampThreeDKnown
                        ? clamp(ampThreeD, HEIGHT_OFF, HEIGHT_HIGH) : UNSET);
                /* On Bose (17/18/19), THREE_D_MODE_CHOICE is the AudioPilot DSP gate (no separate SurroundOnOff). */
                if (wantOn && boseAmp && (wantThreeD == UNSET || wantThreeD <= HEIGHT_OFF)) {
                    wantThreeD = HEIGHT_LOW;
                }
            } else if (profile == PROFILE_CP_2_0) {
                wantSurround = (upmix != CarPlaySettingsUi.LEVEL_OFF)
                    ? surroundMin
                    : (cp20Surround != UNSET ? clamp(cp20Surround, surroundMin, surroundMax) : surroundMin);
                int h20 = (cp20Height != UNSET) ? clamp(cp20Height, HEIGHT_OFF, HEIGHT_HIGH)
                    : (amp512 ? HEIGHT_LOW : HEIGHT_OFF);
                wantThreeD = (amp512 && upmix == CarPlaySettingsUi.LEVEL_OFF) ? HEIGHT_OFF : h20;
                /* Never toggle SurroundOnOff=0 between CarPlay formats (avoids ~1 s amp mute). */
                wantOn = amp512
                    ? true
                    : !(ampSurroundOn == 0 && wantSurround == surroundMin && wantThreeD == HEIGHT_OFF);
            } else if (profile == PROFILE_CP_5_1) {
                wantSurround = (cp51Surround != UNSET)
                    ? clamp(cp51Surround, surroundMin, surroundMax) : surroundMin;
                wantThreeD = (cp51Height != UNSET)
                    ? clamp(cp51Height, HEIGHT_OFF, HEIGHT_HIGH)
                    : (amp512 ? HEIGHT_LOW : HEIGHT_OFF);
                wantOn = amp512
                    ? true
                    : !(ampSurroundOn == 0 && wantSurround == surroundMin && wantThreeD == HEIGHT_OFF);
            } else {
                /* PROFILE_CP_5_1_2: discrete 8ch Atmos, Symphoria Surround always min,
                 * 3D Height trim locked to HEIGHT_LOW (0 dB unity TFL/TFR gain). */
                wantSurround = surroundMin;
                wantThreeD = HEIGHT_LOW;
                wantOn = true;
            }

            haveDesired = true;
            desiredSurroundOn = wantOn;
            desiredSurroundLevel = wantSurround;
            desiredThreeD = wantThreeD;
            reconcileUntilMs = System.currentTimeMillis() + RECONCILE_WINDOW_MS;
            reconcileResendsLeft = MAX_AMP_RESENDS;

            if (scheduleFollowUp) {
                scheduleFollowUpReconcileLocked();
            } else {
                cancelReconcileTaskLocked();
            }
        }

        if (profile != PROFILE_GENERAL) {
            SoundControlUi.cancelBootSurroundRestore();
        }
        if (profileChanged) {
            Log.i(TAG, "active profile -> " + profileName(profile)
                + " (dsp=" + (wantOn ? "on" : "off")
                + " surr=" + wantSurround + " 3d=" + wantThreeD + ")");
        }
        postApplyToAmp(false);
    }

    private static void cancelReconcileTaskLocked() {
        if (pendingReconcileTask != null) {
            try { pendingReconcileTask.cancel(); } catch (Throwable ignored) {}
            pendingReconcileTask = null;
        }
    }

    private static TimerTask newReconcileTask() {
        return new TimerTask() {
            public void run() {
                try {
                    synchronized (LOCK) {
                        if (pendingReconcileTask != this) return;
                        pendingReconcileTask = null;
                    }
                    postApplyToAmp(true);
                } catch (Throwable t) {
                    Log.w(TAG, "reconcile timer failed: " + t);
                }
            }
        };
    }

    private static void scheduleFollowUpReconcileLocked() {
        cancelReconcileTaskLocked();
        try {
            if (reconcileTimer == null) {
                reconcileTimer = new Timer(true);
            }
            TimerTask task = newReconcileTask();
            pendingReconcileTask = task;
            reconcileTimer.schedule(task, SOURCE_RECONCILE_DELAY_MS);
        } catch (Throwable t) {
            try { if (reconcileTimer != null) reconcileTimer.cancel(); } catch (Throwable ignored) {}
            reconcileTimer = null;
            pendingReconcileTask = null;
            try {
                reconcileTimer = new Timer(true);
                TimerTask retryTask = newReconcileTask();
                pendingReconcileTask = retryTask;
                reconcileTimer.schedule(retryTask, SOURCE_RECONCILE_DELAY_MS);
            } catch (Throwable t2) {
                try { if (reconcileTimer != null) reconcileTimer.cancel(); } catch (Throwable ignored) {}
                reconcileTimer = null;
                pendingReconcileTask = null;
                Log.w(TAG, "scheduleFollowUpReconcile failed: " + t2);
            }
        }
    }

    private static void postApplyToAmp(final boolean isReconcile) {
        IFrameworkAccess f = fw;
        if (f == null) f = SoundControlUi.getFramework();
        if (f == null || f.getHMIService() == null) return;
        EventDispatcher d = f.getHMIService().getEventDispatcher();
        if (d == null) return;
        Runnable job = new Runnable() {
            public void run() {
                applyDesiredOnHmiThread(isReconcile);
            }
        };
        if (d.isDispatchThread()) {
            job.run();
        } else {
            try { d.postEvent(new RunnableEvent(job)); }
            catch (Throwable ignored) {}
        }
    }

    static void applyDesiredOnHmiThread() {
        applyDesiredOnHmiThread(false);
    }

    static void applyDesiredOnHmiThread(boolean isReconcile) {
        if (!SoundControlUi.surroundSupported()) return;
        int profile;
        boolean wantOn;
        int wantSurround;
        int wantThreeD;
        int curOn;
        boolean curOnKnown;
        boolean needSendOn;
        int curSurround;
        boolean curSurroundKnown;
        int surrBase;
        int curThreeD;
        boolean curThreeDKnown;
        boolean threeDInFlightSame;
        long now = System.currentTimeMillis();
        synchronized (LOCK) {
            if (!haveDesired) return;
            profile = activeProfile;
            wantOn = desiredSurroundOn;
            wantSurround = desiredSurroundLevel;
            wantThreeD = desiredThreeD;
            curOn = ampSurroundOn;
            curOnKnown = ampSurroundOnKnown;
            boolean onInFlight = !isReconcile && surroundOnCmdSentAtMs > 0L
                && (now - surroundOnCmdSentAtMs) < SURROUND_INFLIGHT_WINDOW_MS;
            if (onInFlight) {
                needSendOn = (sentSurroundOn != wantOn);
            } else if (curOnKnown) {
                needSendOn = ((curOn != 0) != wantOn);
            } else {
                needSendOn = wantOn ? !sentSurroundOnWhenUnknown : true;
            }
            curSurround = ampSurroundLevel;
            curSurroundKnown = ampSurroundLevelKnown;
            boolean surrInFlight = !isReconcile && pendingSurroundTarget != UNSET
                && surroundCmdSentAtMs > 0L
                && (now - surroundCmdSentAtMs) < SURROUND_INFLIGHT_WINDOW_MS;
            surrBase = surrInFlight ? pendingSurroundTarget
                : (curSurroundKnown ? curSurround : UNSET);
            curThreeD = ampThreeD;
            curThreeDKnown = ampThreeDKnown;
            threeDInFlightSame = !isReconcile && sentThreeD == wantThreeD
                && threeDCmdSentAtMs > 0L
                && (now - threeDCmdSentAtMs) < SURROUND_INFLIGHT_WINDOW_MS;
        }

        applyingToAmp = true;
        try {
            boolean turnedOn = false;
            /* 1. SurroundOnOff: ONLY send when state differs or is still unknown (avoids ~1 s Alpine B&O mute). */
            if (needSendOn) {
                if (SoundControlUi.applySurroundOnOffFromProfile(wantOn)) {
                    synchronized (LOCK) {
                        sentSurroundOn = wantOn;
                        if (!curOnKnown) {
                            sentSurroundOnWhenUnknown = wantOn;
                        }
                        surroundOnCmdSentAtMs = System.currentTimeMillis();
                    }
                    Log.i(TAG, "amp DSP -> " + (wantOn ? "on" : "off")
                        + " (cur=" + (curOnKnown ? (curOn != 0 ? "on" : "off") : "unknown")
                        + (isReconcile ? " reconcile" : "") + ")");
                    turnedOn = wantOn;
                } else {
                    Log.w(TAG, "amp DSP skipped: surroundModel not ready (want=" + (wantOn ? "on" : "off") + ")");
                }
            }
            if (wantOn) {
                /* 2. Surround level (seamless delta via stock SurroundRange). */
                if (wantSurround != UNSET) {
                    int base = (surrBase != UNSET) ? surrBase : SoundControlUi.getAmpSurroundLevelValue();
                    int delta = wantSurround - base;
                    if (delta != 0) {
                        synchronized (LOCK) {
                            pendingSurroundTarget = wantSurround;
                            surroundCmdSentAtMs = System.currentTimeMillis();
                        }
                        if (SoundControlUi.applySurroundLevelDeltaFromProfile(delta)) {
                            if (profile != PROFILE_GENERAL) {
                                synchronized (LOCK) {
                                    carPlayModifiedSurround = true;
                                }
                            }
                        } else {
                            synchronized (LOCK) {
                                if (pendingSurroundTarget == wantSurround) {
                                    pendingSurroundTarget = UNSET;
                                    surroundCmdSentAtMs = 0L;
                                }
                            }
                            Log.w(TAG, "amp Surround skipped: surroundLevelModel not ready (want=" + wantSurround + ")");
                        }
                    }
                }
                /* 3. 3D effect / Height level (seamless choice via stock ThreeDMode). */
                boolean forceThreeDAfterOn = turnedOn && SoundControlUi.separateThreeDGatingAmp();
                if (wantThreeD != UNSET && (forceThreeDAfterOn
                        || (!threeDInFlightSame && (!curThreeDKnown || curThreeD != wantThreeD)))) {
                    synchronized (LOCK) {
                        sentThreeD = wantThreeD;
                        threeDCmdSentAtMs = System.currentTimeMillis();
                    }
                    if (SoundControlUi.applyThreeDModeFromProfile(wantThreeD)) {
                        if (profile != PROFILE_GENERAL) {
                            synchronized (LOCK) {
                                carPlayModifiedThreeD = true;
                            }
                        }
                        Log.i(TAG, "amp 3D -> " + wantThreeD
                            + " (cur=" + (curThreeDKnown ? String.valueOf(curThreeD) : "unknown")
                            + (isReconcile ? " reconcile" : "") + ")");
                    } else {
                        synchronized (LOCK) {
                            if (sentThreeD == wantThreeD) {
                                sentThreeD = UNSET;
                                threeDCmdSentAtMs = 0L;
                            }
                        }
                        Log.w(TAG, "amp 3D skipped: threeDModel not ready (want=" + wantThreeD + ")");
                    }
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "applyDesiredOnHmiThread failed: " + t);
        } finally {
            applyingToAmp = false;
        }
    }

    private static void notifyUi() {
        final UiListener l = uiListener;
        IFrameworkAccess f = fw;
        if (f == null) f = SoundControlUi.getFramework();
        EventDispatcher d = (f != null && f.getHMIService() != null)
            ? f.getHMIService().getEventDispatcher() : null;
        Runnable job = new Runnable() {
            public void run() {
                SoundControlUi.syncProfileModelsFromState();
                if (l != null) {
                    try { l.onProfilesStateChanged(); } catch (Throwable ignored) {}
                }
            }
        };
        if (d == null || d.isDispatchThread()) {
            job.run();
        } else {
            try { d.postEvent(new RunnableEvent(job)); }
            catch (Throwable ignored) {}
        }
    }

    public static String profileName(int profile) {
        switch (profile) {
            case PROFILE_GENERAL:  return "General";
            case PROFILE_CP_2_0:   return "CarPlay 2.0";
            case PROFILE_CP_5_1:   return "CarPlay 5.1";
            case PROFILE_CP_5_1_2: return "CarPlay 5.1.2";
            default:               return "unknown(" + profile + ")";
        }
    }

    public static String formatName(int fmt) {
        switch (fmt) {
            case FMT_NONE:  return "none";
            case FMT_2_0:   return "2.0";
            case FMT_5_1:   return "5.1";
            case FMT_5_1_2: return "5.1.2";
            default:        return "unknown(" + fmt + ")";
        }
    }

    private static int clamp(int v, int lo, int hi) {
        if (v < lo) return lo;
        if (v > hi) return hi;
        return v;
    }
}
