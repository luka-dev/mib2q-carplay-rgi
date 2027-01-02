/*
 * Policy for CarPlay entertainment audio focus persistence and cold-boot silence.
 *
 * Stock TerminalMode skips storing 43/48 in its persistent audio source slot
 * (namespace 1008, key 2) and releases focus back to lastAudioContext (typically
 * FM Tuner) whenever playback stops or at disconnect/shutdown.  Keeping CarPlay
 * audio remembered across ignition cycles requires:
 *   1. Persisting our own marker (namespace 1009, key 1017, registered in
 *      FlushValuesDict) while focus 43/48 is active;
 *   2. Claiming entertainment audio focus 48 at AudioManager startup (before
 *      Tuner plays, or immediately silencing Tuner if it started first) when
 *      the marker or LastmodeHandler reports CarPlay was the last audio source;
 *   3. Clearing the marker immediately on an explicit manual switch to a
 *      non-CarPlay audio source (Radio/Media).  The MMI's own fallback to such a
 *      source after a disconnect is no choice: it counts once it has run for
 *      FALLBACK_LISTEN_MS with the MMI and the ignition on, so that a phone that
 *      leaves the parked car first does not make USB start at the next drive.
 *      CarPlayLastSource puts the marker into the MMI's own last mode as well;
 *   4. Reporting that hold to CarplayDSILifecycleController.startService, so the
 *      initial MAIN_AUDIO mode offers the slot to the phone instead of claiming it.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.core;

import com.luka.carplay.connectivity.CarPlayBtProfileGuard;
import com.luka.carplay.framework.Log;
import de.audi.app.terminalmode.IContext;
import de.audi.app.terminalmode.audio.IAudioManager;
import de.audi.app.terminalmode.dsi.AbstractDispatcherRunnable;
import de.audi.atip.audio.IAudioFocusManager;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.start.ILastmodeHandler;
import de.audi.atip.startup.ILastmodeHandlerExtended;
import de.audi.atip.storage.IStorageAccess;
import de.audi.tghu.storage.FlushValuesDict;

public final class CarPlayAudioFocusPolicy {
    private static final String TAG = "AudioFocusPolicy";
    public static final int STORAGE_NAMESPACE = 1009;
    public static final int KEY_LAST_AUDIO_CARPLAY = 1017;
    /** The MMI's fallback comes within this time after a disconnect; also the timer's step. */
    public static final long DISCONNECT_CLEAR_DELAY_MS = 5000L;
    public static final long FALLBACK_LISTEN_MS = 300000L;
    private static final long BOOT_ACK_WINDOW_MS = 3000L;
    private static final int APP_TERMINALMODE_UI = 43;
    private static final int APP_TERMINALMODE_AUDIO = 48;

    private static final Object LOCK = new Object();
    private static boolean storageRegistered;
    private static IContext context;
    private static IAudioManager audioManager;
    private static int cachedPersistedFlag = -1;
    private static boolean bootHoldPending;
    private static boolean awaitingBootFocusAck;
    private static boolean bootStaleFocusAbsorbed;
    private static long bootAckDeadlineMs;
    private static long suppressDisconnectClearUntilMs;
    private static int disconnectClearGen;
    /** The source the MMI fell back to; -1 = none. */
    private static int fallbackApp = -1;
    private static long fallbackListenedMs;
    private static boolean triggeredFirstAudio;
    private static volatile int focusApp = -1;

    private CarPlayAudioFocusPolicy() { }

    /** Reset static state for headless unit tests. */
    public static void resetForTest() {
        synchronized (LOCK) {
            context = null;
            audioManager = null;
            cachedPersistedFlag = -1;
            bootHoldPending = false;
            awaitingBootFocusAck = false;
            bootStaleFocusAbsorbed = false;
            bootAckDeadlineMs = 0L;
            suppressDisconnectClearUntilMs = 0L;
            disconnectClearGen++;
            triggeredFirstAudio = false;
            fallbackApp = -1;
            fallbackListenedMs = 0L;
            focusApp = -1;
        }
        CarPlayLastSource.set(false);
    }

    /** Called at the start of stock AudioManager.init(). */
    public static void onAudioManagerInit(IContext ctx, IAudioManager mgr) {
        if (!storageRegistered) {
            storageRegistered = true;
            try {
                FlushValuesDict.register(STORAGE_NAMESPACE, KEY_LAST_AUDIO_CARPLAY);
            } catch (Throwable t) {
                Log.w(TAG, "FlushValuesDict register failed: " + t);
            }
        }
        int stored = readStoredFlag(ctx);
        int lmAudio = readLastmodeAudio(ctx);
        boolean shouldHoldBoot = (stored == 1) || (lmAudio == APP_TERMINALMODE_AUDIO);
        synchronized (LOCK) {
            context = ctx;
            audioManager = mgr;
            cachedPersistedFlag = stored;
            bootHoldPending = shouldHoldBoot;
            awaitingBootFocusAck = false;
            bootStaleFocusAbsorbed = false;
            bootAckDeadlineMs = 0L;
            suppressDisconnectClearUntilMs = 0L;
            disconnectClearGen++;
            triggeredFirstAudio = false;
            fallbackApp = -1;
        }
        CarPlayLastSource.set(shouldHoldBoot);
        if (shouldHoldBoot) {
            Log.i(TAG, "cold-boot hold armed (stored=" + stored + " lmAudio=" + lmAudio + ")");
        }
        if (lmAudio == APP_TERMINALMODE_AUDIO) {
            triggerFirstAudioOnce(ctx);
        }
    }

    /** Called when AudioManager$3 binds the real IAudioFocusManager. */
    public static void onAudioFocusManagerBound(IAudioFocusManager focusMgr, IAudioManager mgr) {
        if (focusMgr == null) {
            return;
        }
        if (focusMgr.getClass().getName().endsWith("NullAudioFocusManager")) {
            return;
        }
        IContext ctx;
        boolean claimBootFocus;
        synchronized (LOCK) {
            ctx = context;
            if (mgr != null) {
                audioManager = mgr;
            }
            claimBootFocus = bootHoldPending;
            if (claimBootFocus) {
                bootHoldPending = false;
                awaitingBootFocusAck = true;
                bootAckDeadlineMs = System.currentTimeMillis() + BOOT_ACK_WINDOW_MS;
            }
        }
        if (ctx != null && readLastmodeAudio(ctx) == APP_TERMINALMODE_AUDIO) {
            triggerFirstAudioOnce(ctx);
        }
        if (claimBootFocus && mgr != null) {
            Log.i(TAG, "claiming entertainment audio focus 48 at boot (silence until CarPlay)");
            try {
                mgr.requestAudioFocus();
            } catch (Throwable t) {
                Log.w(TAG, "requestAudioFocus at boot failed: " + t);
            }
        }
    }

    /** Called at the end of AudioManager$AudioFocusClient$1.run() for terminal 0. */
    public static void onAudioFocusChanged(int appId, boolean isTerminalMode, IAudioManager mgr) {
        boolean isCpAudio = isTerminalMode || appId == APP_TERMINALMODE_UI || appId == APP_TERMINALMODE_AUDIO;
        focusApp = isCpAudio ? -1 : appId;
        Log.i(TAG, "entertainment focus appId=" + appId + " carplay=" + isCpAudio);
        try {
            com.luka.carplay.tone.SoundProcessingProfiles.onAudioFocusSourceChanged(isCpAudio);
        } catch (Throwable ignored) { }
        IContext ctx;
        int persistTarget = -1;
        synchronized (LOCK) {
            ctx = context;
            if (isCpAudio) {
                bootHoldPending = false;
                awaitingBootFocusAck = false;
                bootStaleFocusAbsorbed = false;
                bootAckDeadlineMs = 0L;
                suppressDisconnectClearUntilMs = 0L;
                disconnectClearGen++;
                fallbackApp = -1;
                if (cachedPersistedFlag != 1) {
                    cachedPersistedFlag = 1;
                    persistTarget = 1;
                }
            } else {
                long now = System.currentTimeMillis();
                if (!bootStaleFocusAbsorbed
                        && (bootHoldPending || (awaitingBootFocusAck && now < bootAckDeadlineMs))) {
                    /* Initial LastmodeHandler$2 callback while boot claim is in flight: preserve flag. */
                    bootStaleFocusAbsorbed = true;
                    return;
                }
                bootHoldPending = false;
                awaitingBootFocusAck = false;
                bootStaleFocusAbsorbed = false;
                bootAckDeadlineMs = 0L;
                if (fallbackApp == appId) return;         /* reported again */
                if (fallbackApp == -1 && now < suppressDisconnectClearUntilMs) {
                    /* The MMI's own doing; onFallbackTimer() decides when it counts. */
                    fallbackApp = appId;
                    return;
                }
                fallbackApp = -1;
                suppressDisconnectClearUntilMs = 0L;
                disconnectClearGen++;
                if (cachedPersistedFlag != 0) {
                    cachedPersistedFlag = 0;
                    persistTarget = 0;
                }
            }
        }
        if (persistTarget != -1) {
            writeStoredFlag(ctx, persistTarget);
            storeLastSource(ctx, persistTarget == 1);
            Log.i(TAG, "persisted lastAudioCarPlay=" + persistTarget + " (appId=" + appId + ")");
        }
    }

    /** The car's application that has the entertainment audio focus (1 Radio, 2 Media, 38 TV),
     *  -1 while it is CarPlay's or not known. */
    public static int carAudioApp() { return isHoldingFocusForPhone() ? -1 : focusApp; }

    /** Re-sync current entertainment audio focus into SoundProcessingProfiles on CarPlay activate. */
    public static void syncCurrentFocusToSoundProfiles() {
        IAudioManager mgr;
        synchronized (LOCK) {
            mgr = audioManager;
        }
        if (mgr == null) return;
        try {
            if (mgr.hasAudioFocus()) {
                com.luka.carplay.tone.SoundProcessingProfiles.onAudioFocusSourceChanged(true);
            }
        } catch (Throwable ignored) {}
    }

    /**
     * True while the MMI entertainment source is TerminalMode, or our own boot claim for it is
     * still in flight: nothing on the car side is playing, the slot is being kept for the phone.
     */
    public static boolean isHoldingFocusForPhone() {
        IAudioManager mgr;
        synchronized (LOCK) {
            if (bootHoldPending
                    || (awaitingBootFocusAck && System.currentTimeMillis() < bootAckDeadlineMs)) {
                return true;
            }
            mgr = audioManager;
        }
        if (mgr == null) return false;
        try {
            return mgr.hasAudioFocus();
        } catch (Throwable t) {
            return false;
        }
    }

    /** Called by ReleaseAudioFocus immediately before releasing to lastAudioContext on real disconnect. */
    public static void onDisconnectRelease(IContext ctx) {
        final int gen;
        synchronized (LOCK) {
            if (ctx != null) {
                context = ctx;
            }
            if (context == null) return;
            suppressDisconnectClearUntilMs = System.currentTimeMillis() + DISCONNECT_CLEAR_DELAY_MS;
            fallbackApp = -1;
            fallbackListenedMs = 0L;
            gen = ++disconnectClearGen;
        }
        scheduleFallbackTimer(gen);
    }

    /** MEDIA or RADIO went to the car: after a fallback the driver wants that source. */
    static void onCarSourceKey() {
        IContext ctx;
        synchronized (LOCK) {
            if (fallbackApp == -1) return;
            ctx = context;
            disconnectClearGen++;
        }
        clearFlag(ctx, "the driver chose a car source after a disconnect");
    }

    private static void scheduleFallbackTimer(final int gen) {
        IContext ctx;
        synchronized (LOCK) {
            ctx = context;
        }
        if (ctx == null || ctx.getDispatcher() == null) return;
        try {
            ctx.getDispatcher().execute(
                new AbstractDispatcherRunnable("CarPlayAudioFocusPolicy.fallback") {
                    public void run() {
                        onFallbackTimer(gen);
                    }
                },
                DISCONNECT_CLEAR_DELAY_MS
            );
        } catch (Throwable t) {
            Log.w(TAG, "schedule fallback timer failed: " + t);
        }
    }

    /** Called at the start of stock AudioManager.deinit(). */
    public static void onAudioManagerDeinit() {
        focusApp = -1;
        synchronized (LOCK) {
            bootHoldPending = false;
            awaitingBootFocusAck = false;
            bootStaleFocusAbsorbed = false;
            bootAckDeadlineMs = 0L;
            suppressDisconnectClearUntilMs = 0L;
            disconnectClearGen++;
            triggeredFirstAudio = false;
            context = null;
            audioManager = null;
        }
    }

    private static void onFallbackTimer(int gen) {
        boolean listening = !CarPlayBtProfileGuard.isPowerStandby() && !CarPlayBtProfileGuard.isClampSOff();
        IContext ctx;
        synchronized (LOCK) {
            if (gen != disconnectClearGen || context == null) {
                return;
            }
            ctx = context;
            suppressDisconnectClearUntilMs = 0L;
            if (cachedPersistedFlag == 0) return;
            if (listening) fallbackListenedMs += DISCONNECT_CLEAR_DELAY_MS;
            listening = fallbackListenedMs >= FALLBACK_LISTEN_MS;
        }
        if (listening) clearFlag(ctx, "car source heard long enough after a disconnect");
        else scheduleFallbackTimer(gen);
    }

    private static void clearFlag(IContext ctx, String reason) {
        synchronized (LOCK) {
            fallbackApp = -1;
            suppressDisconnectClearUntilMs = 0L;
            if (cachedPersistedFlag == 0) return;
            cachedPersistedFlag = 0;
        }
        writeStoredFlag(ctx, 0);
        storeLastSource(ctx, false);
        Log.i(TAG, "cleared lastAudioCarPlay=0: " + reason);
    }

    /** The MMI has stored its last mode already when the focus change arrives here: store it again. */
    private static void storeLastSource(IContext ctx, boolean carPlay) {
        CarPlayLastSource.set(carPlay);
        try {
            IFrameworkAccess fw = ctx != null ? ctx.getFramework() : null;
            ILastmodeHandler lm = fw != null ? fw.getLastmodeHandler() : null;
            if (lm instanceof ILastmodeHandlerExtended) ((ILastmodeHandlerExtended)lm).writePersistentLastMode();
        } catch (Throwable t) {
            Log.w(TAG, "last mode not stored: " + t);
        }
    }

    private static void triggerFirstAudioOnce(IContext ctx) {
        synchronized (LOCK) {
            if (triggeredFirstAudio) {
                return;
            }
            triggeredFirstAudio = true;
        }
        try {
            IFrameworkAccess fw = ctx != null ? ctx.getFramework() : null;
            ILastmodeHandler lm = fw != null ? fw.getLastmodeHandler() : null;
            if (lm != null) {
                lm.triggerFirstAudio(ctx.getTerminalId());
                Log.i(TAG, "triggered first audio for TerminalModeAudio (48)");
            }
        } catch (Throwable t) {
            Log.w(TAG, "triggerFirstAudio failed: " + t);
        }
    }

    private static int readLastmodeAudio(IContext ctx) {
        try {
            IFrameworkAccess fw = ctx != null ? ctx.getFramework() : null;
            ILastmodeHandler lm = fw != null ? fw.getLastmodeHandler() : null;
            if (lm != null) {
                return lm.getLastmodeAudio(ctx.getTerminalId());
            }
        } catch (Throwable ignored) { }
        return -1;
    }

    private static int readStoredFlag(IContext ctx) {
        try {
            IFrameworkAccess fw = ctx != null ? ctx.getFramework() : null;
            IStorageAccess storage = fw != null ? fw.getStorageMgr() : null;
            if (storage != null) {
                return storage.getInt(STORAGE_NAMESPACE, KEY_LAST_AUDIO_CARPLAY, 0);
            }
        } catch (Throwable ignored) { }
        return 0;
    }

    private static void writeStoredFlag(IContext ctx, int value) {
        try {
            IFrameworkAccess fw = ctx != null ? ctx.getFramework() : null;
            IStorageAccess storage = fw != null ? fw.getStorageMgr() : null;
            if (storage != null) {
                storage.setInt(STORAGE_NAMESPACE, KEY_LAST_AUDIO_CARPLAY, value);
            }
        } catch (Throwable t) {
            Log.w(TAG, "writeStoredFlag failed: " + t);
        }
    }
}
