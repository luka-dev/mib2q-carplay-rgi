/*
 * CarPlayPhoneSMM - the stock HU phone state machine, minus the CarPlay popup.
 *
 * Inside the phone app, five entry choices pick the "Your iPhone is in Apple CarPlay
 * mode" popup first: transitions 300002 / 301320 / 301327 / 301389 / 301447, branch 0,
 * each guarded by SHOW_CAR_PLAY_DISCLAIMER_CHOICE (301049) == 1.  History re-entries from
 * the MMI Main Menu re-enter state 300553 (telCarPlayDisclaimer_compound) directly via
 * execEnterAction without passing those guards (state flag 15: enter bit 2 enabled,
 * exit bit 4 enabled, focus bit 1024 disabled across all supported trains).
 *
 * Both checkGuard and execEnterAction route through CarPlayDisclaimerSkip.openPhone()
 * with per-terminal entry deduplication cleared in execExitAction, so each committed
 * entry sends mobilephone: and flips 4095 exactly once while keeping super enter/exit
 * drawer calls balanced.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.telephony;

import com.luka.carplay.framework.Log;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.modelaccess.ChoiceModelApp;
import de.audi.atip.statemachine.SMServices;
import de.audi.tghu.phone.sm.PhoneSMM;

public class CarPlayPhoneSMM extends PhoneSMM {
    private static final String TAG = "Telephony";
    private static final int TEL_CARPLAY_DISCLAIMER_STATE = 300553;
    private static final int SHOW_CAR_PLAY_DISCLAIMER_CHOICE = 301049;
    private static boolean choiceReadWarned;

    public CarPlayPhoneSMM(IFrameworkAccess framework, int n, String name) {
        super(framework, n, name);
    }

    public boolean checkGuard(int transition, int branch) {
        boolean taken = super.checkGuard(transition, branch);
        if (taken && branch == 0 && isDisclaimerEntry(transition)) {
            CarPlayDisclaimerSkip.openPhone(getFramework(), getTerminalID(), "phone transition " + transition);
        }
        return taken;
    }

    public void execEnterAction(SMServices sm, int state) {
        super.execEnterAction(sm, state);
        if (state == TEL_CARPLAY_DISCLAIMER_STATE && isCarPlayDisclaimerActive()) {
            CarPlayDisclaimerSkip.openPhone(getFramework(), getTerminalID(), "phone enter " + state);
        }
    }

    public void execExitAction(SMServices sm, int state) {
        super.execExitAction(sm, state);
        if (state == TEL_CARPLAY_DISCLAIMER_STATE) {
            CarPlayDisclaimerSkip.onPhoneDisclaimerExit(getTerminalID());
        }
    }

    private boolean isCarPlayDisclaimerActive() {
        try {
            IFrameworkAccess fw = getFramework();
            if (fw == null) return false;
            ChoiceModelApp model = fw.getHmiServiceApp().getChoiceModel(SHOW_CAR_PLAY_DISCLAIMER_CHOICE);
            return model != null && model.getValue() == 1;
        } catch (Throwable t) {
            if (!choiceReadWarned) {
                choiceReadWarned = true;
                Log.w(TAG, "Failed to read SHOW_CAR_PLAY_DISCLAIMER_CHOICE (301049): " + t);
            }
            return false;
        }
    }

    private static boolean isDisclaimerEntry(int t) {
        return t == 300002 || t == 301320 || t == 301327 || t == 301389 || t == 301447;
    }
}
