/*
 * CarPlaySystemSMM - the stock system state machine, minus the CarPlay popup on TEL.
 *
 * The TEL key enters the phone app through system transition 833 (state 484), whose
 * branch 0 (SHOW_CAR_PLAY_DISCLAIMER_CHOICE 301049 == 1) targets the phone's
 * telCarPlayDisclaimer_compound directly, without passing any PhoneSMM guard.  When it
 * is taken we press "Switch to Apple CarPlay" for the user (CarPlayDisclaimerSkip).
 * Same transition and guard on MU1316 US, MU1329 EU and MU1003 CN; this only subclasses,
 * so each firmware keeps its own SystemSMM.
 *
 * Plus a way into Connection manager -> CarPlay settings from anywhere (the "CarPlay
 * settings" row in Sound, SoundControlUi).  Stock already has one global jump into
 * Connection manager: event 2500011 at state 295 (above every application) goes to state
 * 260, whose include-jump transition 559 enters "connectivityCenter" and hands it 2500011.
 * We add a second trigger at 295, the Connection manager's own CarPlay event 2500228, on
 * a new transition to 260, and hand that event to the include instead.  Inside Connection
 * manager the event never reaches 295: its own state takes it, as from its Options menu.
 * The stock tables are checked first and left alone if they are not the ones described.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.telephony;

import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.statemachine.SMServices;
import de.audi.tghu.system.sm.SystemSMM;

public class CarPlaySystemSMM extends SystemSMM {
    private static final int TEL_ENTRY_TRANSITION = 833;
    private static final int EV_CARPLAY_SETTINGS = 2500228;   // SMEventConnectivity.RD_CM_OPT_ABOUT_CAR_PLAY
    private static final int EV_STOCK_JUMP = 2500011;          // the stock jump into Connection manager
    private static final int ST_GLOBAL = 295, ST_JUMP = 260, TR_INCLUDE_JUMP = 559;
    // no initialisers: init() runs inside the super constructor and they would run after it
    private int trCarPlaySettings;
    private long toCarPlaySettingsAt;   // when our transition fired; 0 = not ours
    private static final long JUMP_WINDOW_MS = 2000;

    public CarPlaySystemSMM(IFrameworkAccess framework, int n, String name) {
        super(framework, n, name);
    }

    protected void init() {
        super.init();
        trCarPlaySettings = -1;
        try { addCarPlaySettingsJump(); }
        catch (Throwable t) { trCarPlaySettings = -1; /* stock tables as they were built */ }
    }

    private void addCarPlaySettingsJump() {
        int[] ev = stateTriggerEventList[ST_GLOBAL], tr = stateOutTransList[ST_GLOBAL];
        if (ev == null || tr == null || ev.length != tr.length
                || super.getTransIncludeJumpEvent(TR_INCLUDE_JUMP) != EV_STOCK_JUMP) return;
        int i = 0;
        while (i < ev.length && ev[i] != EV_STOCK_JUMP) i++;
        if (i == ev.length || transTrgtStateList[tr[i]] == null || transTrgtStateList[tr[i]].length != 1
                || transTrgtStateList[tr[i]][0] != ST_JUMP) return;
        for (int k = 0; k < ev.length; k++) if (ev[k] == EV_CARPLAY_SETTINGS) return;

        // every table is complete before any is installed, and the state's lists go in last:
        // a transition is only reachable through them
        int t = transFlagList.length;                           // the new transition's id
        int[] flags = new int[t + 1];
        int[][] targets = new int[t + 1][], targetFlags = new int[t + 1][];
        System.arraycopy(transFlagList, 0, flags, 0, t);
        System.arraycopy(transTrgtStateList, 0, targets, 0, t);
        System.arraycopy(transTrgtFlagList, 0, targetFlags, 0, t);
        flags[t] = 8;                                           // has an action (Transition.hasAction)
        targets[t] = new int[]{ST_JUMP};
        targetFlags[t] = new int[]{0};
        int[] ev2 = new int[ev.length + 1], tr2 = new int[tr.length + 1];
        System.arraycopy(ev, 0, ev2, 0, ev.length);
        System.arraycopy(tr, 0, tr2, 0, tr.length);
        ev2[ev.length] = EV_CARPLAY_SETTINGS;
        tr2[tr.length] = t;
        transFlagList = flags;
        transTrgtStateList = targets;
        transTrgtFlagList = targetFlags;
        stateTriggerEventList[ST_GLOBAL] = ev2;
        stateOutTransList[ST_GLOBAL] = tr2;
        trCarPlaySettings = t;
    }

    /** Our transition's action: remember where this jump is headed.  HMI thread, like the read below. */
    public void execTransitionAction(SMServices sm, int transition, int branch) {
        if (transition == trCarPlaySettings && trCarPlaySettings >= 0) {
            toCarPlaySettingsAt = System.currentTimeMillis();
            return;
        }
        super.execTransitionAction(sm, transition, branch);
    }

    /** The interpreter asks while it handles the same event that fired our transition, and only
     *  if Connection manager is bound to the slot.  If it was not, nobody reads the mark: so it
     *  expires, and a later stock jump (Bluetooth pairing) is not sent to CarPlay settings.
     *  ponytail: a time window, not an exit hook; the stock route has no action on every way out. */
    public int getTransIncludeJumpEvent(int transition) {
        if (transition == TR_INCLUDE_JUMP && toCarPlaySettingsAt != 0) {
            long age = System.currentTimeMillis() - toCarPlaySettingsAt;
            toCarPlaySettingsAt = 0;
            if (age >= 0 && age < JUMP_WINDOW_MS) return EV_CARPLAY_SETTINGS;
        }
        return super.getTransIncludeJumpEvent(transition);
    }

    public boolean checkGuard(int transition, int branch) {
        boolean taken = super.checkGuard(transition, branch);
        if (taken && branch == 0 && transition == TEL_ENTRY_TRANSITION)
            CarPlayDisclaimerSkip.openPhone(getFramework(), getTerminalID(), "system transition " + transition);
        return taken;
    }
}
