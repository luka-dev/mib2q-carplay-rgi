/*
 * CarPlayDisclaimerSkip - skips the HU's "Your iPhone is in Apple CarPlay mode" popup
 * and switches the MMI to Apple CarPlay.
 *
 * With CarPlay active the HU puts up "Your iPhone is in Apple CarPlay mode" (phone state
 * telCarPlayDisclaimer_compound, 300553) whenever the phone app is entered.  Its button is
 * SWITCH_TO_CARPLAY_BUTTON, which stock CoMaCarplayHandler turns into a flip of
 * SWITCH_TO_TERMINAL_MODE_CHOICE (4095); system mediator 76 maps that change to event
 * 2000 SWITCH_TO_TERMINAL_MODE, which the system root state takes to CarPlay (state 253).
 *
 * Phone entry paths (SystemSMM transition 833, PhoneSMM entry guards, and PhoneSMM state
 * 300553 execEnterAction on history re-entry) call openPhone(), which:
 *   1. Deduplicates guard -> enter for the same terminal entry (cleared on state 300553
 *      exit so a subsequent deliberate re-entry is never suppressed).
 *   2. Requests CarPlay Phone via ConsoleKeyCarPlay.perform(ACTION_PHONE) ("mobilephone:"
 *      with numeric UI_PHONE fallback), isolated so a missing or throwing requester never
 *      blocks the MMI switch.
 *   3. Unconditionally flips SWITCH_TO_TERMINAL_MODE_CHOICE (4095) regardless of whether
 *      DSI still reports DEVICE ownership during the native transition.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.telephony;

import com.luka.carplay.framework.Log;
import com.luka.carplay.input.ConsoleKeyCarPlay;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.modelaccess.ChoiceModelApp;

public final class CarPlayDisclaimerSkip {
    private static final String TAG = "Telephony";
    private static final int SWITCH_TO_TERMINAL_MODE_CHOICE = 4095;
    private static final long REPRESS_GUARD_MS = 1000;
    private static final int MAX_TERMINALS = 4;

    private static long lastPress;
    private static boolean pressInFlight;

    /* Per-terminal guard that deduplicates checkGuard -> execEnterAction for a single
     * phone disclaimer entry without blocking unrelated console keys, presets, VC dials,
     * other terminals, or a fresh entry after exiting state 300553. */
    private static final long[] phoneEntryAt = new long[MAX_TERMINALS];
    private static final boolean[] phoneEntryInFlight = new boolean[MAX_TERMINALS];

    private CarPlayDisclaimerSkip() {}

    private static int terminalSlot(int terminal) {
        return (terminal >= 0 && terminal < MAX_TERMINALS) ? terminal : 0;
    }

    /** Clears the per-terminal Phone disclaimer entry marker when state 300553 exits. */
    public static void onPhoneDisclaimerExit(int terminal) {
        int slot = terminalSlot(terminal);
        synchronized (CarPlayDisclaimerSkip.class) {
            phoneEntryAt[slot] = 0L;
            phoneEntryInFlight[slot] = false;
        }
    }

    /** The CarPlay phone disclaimer is about to be entered on {@code terminal} by {@code source}:
     *  request CarPlay Phone ("mobilephone:") once per entry and unconditionally flip 4095. */
    public static void openPhone(IFrameworkAccess framework, String source) {
        openPhone(framework, 0, source);
    }

    public static void openPhone(IFrameworkAccess framework, int terminal, String source) {
        int slot = terminalSlot(terminal);
        long now = System.currentTimeMillis();
        synchronized (CarPlayDisclaimerSkip.class) {
            if (phoneEntryInFlight[slot]) return;
            long prev = phoneEntryAt[slot];
            if (prev != 0L && now >= prev && now - prev < REPRESS_GUARD_MS) return;
            phoneEntryInFlight[slot] = true;
        }
        boolean performed = false;
        try {
            performed = ConsoleKeyCarPlay.perform(ConsoleKeyCarPlay.ACTION_PHONE);
        } catch (Throwable t) {
            Log.w(TAG, "CarPlay Phone request failed (" + source + "): " + t);
        }
        boolean switched = flipTerminalMode(framework, source, true);
        long done = System.currentTimeMillis();
        synchronized (CarPlayDisclaimerSkip.class) {
            phoneEntryInFlight[slot] = false;
            /* Commit the entry marker only if the switch or Phone URL request actually went through;
             * a failed/null attempt must not suppress the valid execEnterAction fallback. */
            if (switched || (framework == null && performed)) {
                phoneEntryAt[slot] = done;
            }
        }
    }

    /** The CarPlay popup is about to be entered (or a console key / preset / VC dial wants
     *  to switch to CarPlay): flip SWITCH_TO_TERMINAL_MODE_CHOICE (4095) with a 1s guard. */
    public static void press(IFrameworkAccess framework, String source) {
        flipTerminalMode(framework, source, false);
    }

    private static boolean flipTerminalMode(IFrameworkAccess framework, String source, boolean bypassGlobalGuard) {
        if (framework == null) return false;
        long now = System.currentTimeMillis();
        synchronized (CarPlayDisclaimerSkip.class) {
            if (pressInFlight) return false;
            if (!bypassGlobalGuard && lastPress != 0L && now >= lastPress && now - lastPress < REPRESS_GUARD_MS) {
                return false;
            }
            pressInFlight = true;
        }
        boolean ok = false;
        try {
            ChoiceModelApp m = framework.getHmiServiceApp().getChoiceModel(SWITCH_TO_TERMINAL_MODE_CHOICE);
            if (m != null) {
                m.setValue(m.getValue() == 0 ? 1 : 0);
                ok = true;
                Log.i(TAG, "CarPlay popup skipped (" + source + ") -> Apple CarPlay");
            }
        } catch (Throwable t) {
            Log.w(TAG, "CarPlay popup skip failed (" + source + "): " + t);   /* stock popup stays */
        } finally {
            long done = System.currentTimeMillis();
            synchronized (CarPlayDisclaimerSkip.class) {
                pressInFlight = false;
                if (ok && !bypassGlobalGuard) {
                    lastPress = done;
                }
            }
        }
        return ok;
    }
}
