/*
 * Navigation Prompt Mixing (#233): how far CarPlay music dips under a CarPlay
 * navigation prompt.
 *
 * Stock: iOS calls DSICarplay duckAudio(duration, volume) and stock
 * SmartphoneManager.duckAudio runs AudioLowering, which requests the car's
 * fixed LOWERING connection (MIBRoot connection 155).  The volume iOS asked
 * for is ignored; the depth is whatever the car's mixer applies.
 *
 * Gentle / Minimal: when CarPlay media is the entertainment source, the duck is
 * not forwarded.  The hook lowers CarPlay media on mpl5_dio_ent itself
 * (CMD_NAV_DUCK, hook/audio/nav_duck.h) by about 8 dB (Gentle) or 4 dB
 * (Minimal), ramped over iOS's duration, and restores it on unduckAudio.  The
 * navigation prompt itself (ann3_dio_ann) is not touched.  It is routed by the
 * ANNOUNCEMENT connection (154): stock TMDeviceControl ...SubsystemActive$Active
 * .enter() requests it when the device becomes active and holds it until the
 * device disconnects, and DIOAudioConnection gives the iOS announcement route
 * only for 154 while it is audible; LOWERING (155) carries no route.  This mod's
 * NAVI-ownership seam does not touch that request.  The hook path is still taken
 * only while 154 reports FADEDIN/STARTED, so if that ever does not hold the duck
 * goes to stock (the worst case is "behaves like Stock").  Not yet heard in a car.
 *
 * In every other case the stock path runs unchanged: setting Stock, another
 * source (radio, USB, Bluetooth) playing, a call / Siri / ringtone active, no
 * hook connection, ANNOUNCEMENT not audible, or a failed send.
 *
 * Symmetry: whoever took the duck also takes its unduck, even when the setting
 * or the source changes in between.  A nested duck re-checks the source, call /
 * Siri and ANNOUNCEMENT conditions: if they no longer allow the hook, it goes to
 * stock and the unduck releases both.  The two holders are tracked separately:
 * "the hook may be lowered" and "stock may hold LOWERING".  A session end
 * releases a hook duck but keeps the stock flag, so a later unduck still reaches
 * stock (a release without a hold is a stock no-op).  Every decision and its
 * bus send happen under one lock, so a session-end release can never be
 * overtaken by a stale lowered duck.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.core;

import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.framework.Log;

public final class NavPromptMixing {
    private static final String TAG = "NavPromptMixing";

    public static final int MODE_STOCK   = 0;
    public static final int MODE_GENTLE  = 1;
    public static final int MODE_MINIMAL = 2;
    public static final int MODE_DEFAULT = MODE_STOCK;

    public static final int UNITY_Q15   = 32768;
    public static final int GENTLE_Q15  = 13045;   /* -8 dB = 0.3981 */
    public static final int MINIMAL_Q15 = 20675;   /* -4 dB = 0.6310 */

    public static final int RAMP_MIN_MS     = 50;
    public static final int RAMP_MAX_MS     = 500;
    public static final int RAMP_DEFAULT_MS = 300;
    public static final int RESET_RAMP_MS   = 200;

    /** DSI main-audio type for media (AirPlay Media -> DSI 2). */
    public static final int MAIN_AUDIO_MEDIA = 2;

    public static final int CMD_VERSION = 1;

    /* What the DSI listener must do with a duckAudio / unduckAudio. */
    public static final int ACTION_FORWARD = 0;   /* stock: CarPlayDSIManager -> AudioLowering */
    public static final int ACTION_HOOK    = 1;   /* send targetQ15/rampMs to the hook, do not forward */
    public static final int ACTION_BOTH    = 2;   /* unduck only: release the hook and forward to stock */

    private NavPromptMixing() { }

    /** Q15 gain of a setting; unity for Stock or an unknown value. */
    public static int settingQ15(int mode) {
        if (mode == MODE_GENTLE) return GENTLE_Q15;
        if (mode == MODE_MINIMAL) return MINIMAL_Q15;
        return UNITY_Q15;
    }

    /** iOS's duration, clamped to 50..500 ms; 0 or less means "not given". */
    public static int clampRampMs(int durationMs) {
        if (durationMs <= 0) return RAMP_DEFAULT_MS;
        if (durationMs < RAMP_MIN_MS) return RAMP_MIN_MS;
        if (durationMs > RAMP_MAX_MS) return RAMP_MAX_MS;
        return durationMs;
    }

    /**
     * Q15 of the level iOS asked for, or -1 when it cannot be read.  The DSI
     * value's unit is not documented: the Apple receiver SDK turns the
     * duckAudio dB into a linear 0..1 volume (default 0.2, -14 dB) before its
     * delegate, so (0, 1) is read as linear and a negative value as dB.  0 and
     * 1.0 are ambiguous (mute or no duck) and are ignored, as is anything
     * deeper than -40 dB.
     */
    public static int iosQ15(double volume) {
        double linear;
        if (Double.isNaN(volume) || Double.isInfinite(volume)) return -1;
        if (volume > 0.0 && volume < 1.0) {
            linear = volume;
        } else if (volume < 0.0 && volume >= -40.0) {
            linear = Math.pow(10.0, volume / 20.0);
        } else {
            return -1;
        }
        if (linear < 0.01) return -1;
        int q = (int) (linear * 32768.0 + 0.5);
        return q > UNITY_Q15 ? UNITY_Q15 : q;
    }

    /**
     * The target for a hook duck: the setting's level, but never deeper than
     * iOS asked for (its request is the ceiling on attenuation).
     */
    public static int targetQ15(int mode, double volume) {
        int setting = settingQ15(mode);
        int ios = iosQ15(volume);
        return ios > setting ? ios : setting;
    }

    /** CMD_NAV_DUCK payload: [u8 ver][u16 LE target Q15][u16 LE ramp ms]. */
    public static byte[] encode(int targetQ15, int rampMs) {
        int t = targetQ15 < 0 ? 0 : (targetQ15 > UNITY_Q15 ? UNITY_Q15 : targetQ15);
        int r = clampRampMs(rampMs);
        return new byte[]{
            (byte) CMD_VERSION,
            (byte) (t & 0xFF), (byte) ((t >> 8) & 0xFF),
            (byte) (r & 0xFF), (byte) ((r >> 8) & 0xFF)
        };
    }

    /**
     * Pure decision state: who may hold the current duck.  No framework, no bus.
     *
     * hookHeld:  we sent the hook a lowered target and no unity since.
     * stockHeld: a duck went to stock AudioLowering (LOWERING may be held) and no
     *            unduck has been forwarded since.  Survives reset(): stock's own
     *            session teardown does not always release LOWERING (a transient
     *            TMDevice bounce or a DSI rebind resets this state mid-session).
     * Both can be set after a nested duck whose hook send failed, or one that went
 * to stock because radio, a call / Siri or a silent ANNOUNCEMENT took over.
     */
    public static final class Decider {
        private boolean hookHeld;
        private boolean stockHeld;
        private boolean lastDuckNested;
        private int targetQ15 = UNITY_Q15;
        private int rampMs = RAMP_DEFAULT_MS;

        /**
         * duckAudio from iOS.  carPlayMedia: CarPlay is the entertainment
         * source and iOS's main audio is media.  phoneOrSpeech: a call, Siri or
         * ringtone holds the main audio.  announcementAudible: stock's CarPlay
         * ANNOUNCEMENT connection (154), which routes the prompt, is FADEDIN or
         * STARTED.
         */
        public synchronized int duck(int mode, boolean carPlayMedia, boolean phoneOrSpeech,
                                     boolean hookReady, boolean announcementAudible,
                                     int durationMs, double volume) {
            rampMs = clampRampMs(durationMs);
            lastDuckNested = hookHeld;
            boolean hookAllowed = carPlayMedia && !phoneOrSpeech && hookReady && announcementAudible;
            if (hookHeld) {
                if (!hookAllowed) {
                    /* A second duck after radio, a call / Siri or a silent ANNOUNCEMENT
                     * took over: the hook would dip only CarPlay media, so stock lowers the
                     * new source.  The hook stays marked (it is still lowered by the first
                     * duck) and the unduck releases both. */
                    stockHeld = true;
                    return ACTION_FORWARD;
                }
                /* A second duck while ours is active and nothing else changed: keep it
                 * with the hook; retarget unless the row was set to Stock meanwhile
                 * (keep the old level). */
                if (mode != MODE_STOCK) targetQ15 = NavPromptMixing.targetQ15(mode, volume);
                return ACTION_HOOK;
            }
            if (stockHeld) return ACTION_FORWARD;
            if (mode == MODE_STOCK || !hookAllowed) {
                stockHeld = true;
                return ACTION_FORWARD;
            }
            targetQ15 = NavPromptMixing.targetQ15(mode, volume);
            hookHeld = true;
            return ACTION_HOOK;
        }

        /**
         * The hook send for the last ACTION_HOOK duck failed: stock takes this
         * duck.  For a nested duck the hook may still be lowered by the earlier
         * one, so it stays marked and the unduck releases both.
         */
        public synchronized void hookSendFailed() {
            stockHeld = true;
            if (!lastDuckNested) {
                hookHeld = false;
                targetQ15 = UNITY_Q15;
            }
        }

        /** The caller forwarded a duck to stock after an exception: stock may hold LOWERING. */
        public synchronized void stockTook() {
            stockHeld = true;
        }

        /** unduckAudio from iOS: ACTION_HOOK, ACTION_BOTH or ACTION_FORWARD. */
        public synchronized int unduck(int durationMs) {
            rampMs = clampRampMs(durationMs);
            boolean hook = hookHeld;
            boolean stock = stockHeld;
            hookHeld = false;
            stockHeld = false;
            targetQ15 = UNITY_Q15;
            if (hook && stock) return ACTION_BOTH;
            if (hook) return ACTION_HOOK;
            /* Stock duck, or none we know of: stock releases LOWERING (a no-op if not held). */
            return ACTION_FORWARD;
        }

        /** Session end: true when a hook duck must be released.  The stock flag stays. */
        public synchronized boolean reset() {
            boolean hook = hookHeld;
            hookHeld = false;
            targetQ15 = UNITY_Q15;
            rampMs = RESET_RAMP_MS;
            return hook;
        }

        public synchronized int targetQ15() { return targetQ15; }
        public synchronized int rampMs() { return rampMs; }
        synchronized boolean hookHeld() { return hookHeld; }
        synchronized boolean stockHeld() { return stockHeld; }
        /** Host tests only: forget everything, including the stock flag. */
        synchronized void clearForTest() {
            hookHeld = false;
            stockHeld = false;
            lastDuckNested = false;
            targetQ15 = UNITY_Q15;
            rampMs = RAMP_DEFAULT_MS;
        }
    }

    /** Where a hook command goes; replaced in host tests. */
    public interface Sender {
        boolean ready();
        boolean send(byte[] payload);
    }

    private static final Sender BUS_SENDER = new Sender() {
        public boolean ready() {
            return CarplayBus.getInstance().isConnected();
        }
        public boolean send(byte[] payload) {
            return CarplayBus.getInstance().sendBinary(CarplayBus.CMD_NAV_DUCK, payload);
        }
    };

    private static final Decider DECIDER = new Decider();
    private static volatile Sender sender = BUS_SENDER;
    private static volatile int mode = MODE_DEFAULT;

    /** CarPlaySettingsUi mirrors the stored MMI choice here. */
    public static void setMode(int m) {
        mode = (m == MODE_GENTLE || m == MODE_MINIMAL) ? m : MODE_STOCK;
    }

    public static int getMode() { return mode; }

    /* -1 = ask SoundProcessingProfiles, 0/1 = fixed (host tests). */
    private static volatile int sourceForTest = -1;

    static void setSenderForTest(Sender s) { sender = s == null ? BUS_SENDER : s; }
    static void setEntertainmentSourceForTest(int carPlay) { sourceForTest = carPlay; }
    static Decider deciderForTest() { return DECIDER; }

    /**
     * DSICarplayListenerImpl.duckAudio, on the DSI dispatcher.  Returns true when
     * the hook took the duck (do not forward to CarPlayDSIManager).  The decision
     * and the send run under the decider's lock, so onSessionEnd (CarPlayApp's
     * lifecycle thread) cannot slip its unity release in before this send.
     */
    public static boolean onDuck(int durationMs, double volume, int mainAudioType,
                                 boolean phoneOrSpeech, boolean announcementAudible) {
        boolean carPlayMedia = mainAudioType == MAIN_AUDIO_MEDIA && carPlayIsEntertainmentSource();
        Sender s = sender;
        int m = mode;
        synchronized (DECIDER) {
            int action = DECIDER.duck(m, carPlayMedia, phoneOrSpeech, s.ready(), announcementAudible,
                                      durationMs, volume);
            if (action == ACTION_HOOK) {
                int target = DECIDER.targetQ15();
                int ramp = DECIDER.rampMs();
                boolean sent;
                try { sent = s.send(encode(target, ramp)); } catch (RuntimeException e) { sent = false; }
                if (sent) {
                    Log.i(TAG, "duck dur=" + durationMs + " vol=" + volume + " -> hook target_q15="
                        + target + " ramp_ms=" + ramp + " (mode=" + m + ")");
                    return true;
                }
                DECIDER.hookSendFailed();
                Log.w(TAG, "duck dur=" + durationMs + " vol=" + volume
                    + ": hook send failed, stock lowering");
                return false;
            }
            Log.i(TAG, "duck dur=" + durationMs + " vol=" + volume + " -> stock lowering (mode=" + m
                + " carplay_media=" + carPlayMedia + " phone_or_speech=" + phoneOrSpeech
                + " announcement=" + announcementAudible + " stock_held=" + DECIDER.stockHeld()
                + " hook_held=" + DECIDER.hookHeld() + ")");
            return false;
        }
    }

    /**
     * DSICarplayListenerImpl.duckAudio forwarded to stock because onDuck or one of
     * its arguments threw: record it, so the unduck releases stock's LOWERING.
     */
    public static void onDuckError() {
        synchronized (DECIDER) {
            DECIDER.stockTook();
        }
    }

    /**
     * DSICarplayListenerImpl.unduckAudio.  Returns true when the hook alone
     * released it (do not forward); false sends it on to stock.
     */
    public static boolean onUnduck(int durationMs) {
        synchronized (DECIDER) {
            int action = DECIDER.unduck(durationMs);
            if (action == ACTION_FORWARD) return false;
            int ramp = DECIDER.rampMs();
            boolean sent = sender.send(encode(UNITY_Q15, ramp));
            Log.i(TAG, "unduck dur=" + durationMs + " -> hook ramp_ms=" + ramp
                + (action == ACTION_BOTH ? " and stock" : "")
                + (sent ? "" : " (send failed; the hook releases on bus loss)"));
            /* ACTION_HOOK: never forward, stock never requested LOWERING for this duck. */
            return action == ACTION_HOOK;
        }
    }

    /** CarPlay session ended or the DSI listener was torn down. */
    public static void onSessionEnd(String why) {
        synchronized (DECIDER) {
            if (DECIDER.reset()) {
                boolean sent = sender.send(encode(UNITY_Q15, RESET_RAMP_MS));
                Log.i(TAG, "session end (" + why + "): released hook duck" + (sent ? "" : " (send failed)"));
            }
        }
    }

    private static boolean carPlayIsEntertainmentSource() {
        int fixed = sourceForTest;
        if (fixed >= 0) return fixed != 0;
        try {
            return com.luka.carplay.tone.SoundProcessingProfiles.isCarPlayEntertainmentSource();
        } catch (Throwable t) {
            return false;
        }
    }
}
