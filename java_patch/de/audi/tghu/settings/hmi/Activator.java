/*
 * Patched de.audi.tghu.settings.hmi.Activator: identical to stock except that the
 * SettingsScreenFactory mirrors the default-on "Wired CarPlay Reminder Only" checkbox
 * (CarPlaySettingsUi.MODEL_WIRED_REMINDER_ONLY) onto the stock MMI Settings -> Mobile
 * device reminder screen (sETTINGSWIRELESSCHARGINGMAIN, 1100076), keeping stock
 * SettingsModelBank, SettingsConditionBank, skin selection, and fallback untouched.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package de.audi.tghu.settings.hmi;

import com.luka.carplay.connectivity.CarPlaySettingsUi;
import de.audi.atip.activator.AbstractHMIActivator;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.HMIConditionBank;
import de.audi.atip.hmi.view.AbstractScreenFactory;
import de.audi.atip.hmi.view.Screen;
import de.audi.atip.model.SettingsModelBank;
import de.audi.tghu.settings.hmi.evohigh.SettingsConditionBank;
import de.audi.tghu.settings.hmi.evohigh.SettingsScreenFactory;

public class Activator extends AbstractHMIActivator {
    private static final int SCREEN_WLC_REMINDER = 1100076; // sETTINGSWIRELESSCHARGINGMAIN (all 5 trains)
    private static final int INTERNAL_ID_WIRED_REMINDER = 1109910;
    private static final int TEXT_WIRED_REMINDER_ONLY = 2501596;      // CarPlaySettingsUi.TEXT_WIRED_REMINDER_ONLY
    private static final int TEXT_WIRED_REMINDER_ONLY_HINT = 2501597; // CarPlaySettingsUi.TEXT_WIRED_REMINDER_ONLY_HINT

    private SettingsScreenFactory instance = null;
    private SettingsConditionBank conditionBank;

    public Activator() {
        super(11, "Settings", System.getProperty("variant.skin", "EvoHigh"), new SettingsModelBank());
    }

    protected synchronized AbstractScreenFactory getScreenFactory() {
        if (this.instance == null) {
            try {
                this.instance = new Factory(this.getFramework());
            } catch (Throwable t) {
                this.instance = null;
            }
            if (this.instance == null) {
                this.instance = new SettingsScreenFactory(this.getFramework());
            }
        }
        return this.instance;
    }

    public HMIConditionBank getConditionBank() {
        if (this.conditionBank == null) {
            this.conditionBank = new SettingsConditionBank((SettingsScreenFactory) this.getScreenFactory());
        }
        return this.conditionBank;
    }

    static final class Factory extends SettingsScreenFactory {
        Factory(IFrameworkAccess fw) {
            super(fw);
        }

        protected Screen createScreen(int id, int terminal) {
            Screen s = super.createScreen(id, terminal);
            if (id == SCREEN_WLC_REMINDER) {
                try {
                    CarPlaySettingsUi.attachWiredReminderRow(s, this.getFramework(), terminal, INTERNAL_ID_WIRED_REMINDER);
                } catch (Throwable t) { /* stock screen unchanged on error */ }
            }
            return s;
        }

        public String getText(int id) {
            if (id == TEXT_WIRED_REMINDER_ONLY || id == TEXT_WIRED_REMINDER_ONLY_HINT) {
                try {
                    return CarPlaySettingsUi.resolveWiredReminderText(id);
                } catch (Throwable t) { /* fall through to stock */ }
            }
            return super.getText(id);
        }

        public int getTextStatus(int id) {
            if (id == TEXT_WIRED_REMINDER_ONLY || id == TEXT_WIRED_REMINDER_ONLY_HINT) {
                return 8;
            }
            return super.getTextStatus(id);
        }

        public String getAltText(int id) {
            if (id == TEXT_WIRED_REMINDER_ONLY || id == TEXT_WIRED_REMINDER_ONLY_HINT) {
                try {
                    return CarPlaySettingsUi.resolveWiredReminderText(id);
                } catch (Throwable t) { /* fall through to stock */ }
            }
            return super.getAltText(id);
        }

        public int getAltTextStatus(int id) {
            if (id == TEXT_WIRED_REMINDER_ONLY || id == TEXT_WIRED_REMINDER_ONLY_HINT) {
                return 8;
            }
            return super.getAltTextStatus(id);
        }
    }
}
