/*
 * Patched de.audi.tghu.terminalmode.hmi.Activator: identical to stock across
 * US MU1316, EU MU1329, CN MU1003, and CN MU1404 except that getScreenFactory()
 * returns a TerminalModeScreenFactory subclass that installs live Dolby Atmos
 * badges inside tERMINALAUDIO (collapsed Now Playing bar + expanded pull-down
 * Entertainment Drawer header).
 */
package de.audi.tghu.terminalmode.hmi;

import com.luka.carplay.tone.EntertainmentDrawerFormatBadge;
import de.audi.atip.activator.AbstractHMIActivator;
import de.audi.atip.hmi.HMIConditionBank;
import de.audi.atip.hmi.view.AbstractScreenFactory;
import de.audi.atip.model.TerminalModeModelBank;
import de.audi.tghu.terminalmode.hmi.evohigh.TerminalModeConditionBank;
import de.audi.tghu.terminalmode.hmi.evohigh.TerminalModeScreenFactory;

public class Activator extends AbstractHMIActivator {
    private TerminalModeScreenFactory instance = null;
    private TerminalModeConditionBank conditionBank;

    public Activator() {
        super(32, "TerminalMode", System.getProperty("variant.skin", "EvoHigh"), new TerminalModeModelBank());
    }

    protected synchronized AbstractScreenFactory getScreenFactory() {
        if (this.instance == null) {
            try {
                this.instance = EntertainmentDrawerFormatBadge.newFactory(this.getFramework());
            } catch (Throwable t) {
                this.instance = null;
            }
            if (this.instance == null) {
                this.instance = new TerminalModeScreenFactory(this.getFramework());
            }
        }
        return this.instance;
    }

    public HMIConditionBank getConditionBank() {
        if (this.conditionBank == null) {
            this.conditionBank = new TerminalModeConditionBank((TerminalModeScreenFactory) this.getScreenFactory());
        }
        return this.conditionBank;
    }
}
