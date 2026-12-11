/*
 * Native Amplifier Unlock on Sound (tone screen 1000001), Sound -> Sound effects
 * (tone screen 1000006), and VNC/GALA rotary (tone screen 1000007):
 *   1. Exposes the stock TONE_SURROUND_ON_OFF_CHOICE (1000116) model as a top-of-menu
 *      "Sound processing" checkbox (wired by stock de.audi.tone.app.sound.SurroundRange to
 *      DSISound.setSurroundOnOff -> MOST FktID 0x0D28 PosX=3, toggling Row 0 Linear
 *      passthrough on Alpine B&O 0x140, and paired with THREE_D_MODE_CHOICE 1000152 /
 *      PosX=4 on Bose 0x160/0x161 and B&O Advanced 0x181), gating both Surround Level
 *      (1000040) and 3D effect (1000152), with Infoline hint 1001007 from lang_data.zip.
 *   2. Unlocks the stock SUBWOOFER_RANGE (1000015, -9..+9) control on external MOST
 *      amplifiers with a physical subwoofer channel (Bose 3D 0x160, B&O Advanced 0x181,
 *      etc.), which report 0..0 over MOST. Internal C674x DSP variants (0x120..0x122 =
 *      1..3) keep their dataset range (0xC0030021): 8RM Standard Sound (0x0122, no sub)
 *      sends 0..0 and stays hidden, 9VD (also 0x0122) sends what its dataset says.
 *   3. Matches the stock VNC / GALA / AudioPilot widget (AMPLIFIER_VARIANT_CHOICE 1000035)
 *      and range (DSP_LEVELLING_RANGE 1000039 / AUDIOPILOT_CHOICE 1000046) to each
 *      amplifier's actual hardware:
 *        - Bose (0x160/0x161/Porsche=17/18/19): stock Checkbox "AudioPilot" (0..1)
 *        - Internal DSP (0x120..0x122=1..3): stock Rotary (0..7)
 *        - Alpine B&O 16ch / Bentley (0x140/0x141/0x151=4/5): stock Rotary (0..7)
 *        - B&O 3D Adv / Bentley Adv / Burmester (0x181/0x182=21/22/23): stock Rotary (0..24)
 *
 *   4. Adds a "CarPlay settings" row at the end of Sound (tone screen 1000005). It fires the
 *      Connection manager's own event for that screen; outside Connection manager the event
 *      reaches the system state machine, which jumps there (CarPlaySystemSMM).
 *
 * CarPlay-specific audio settings (Spatial Audio + UpMix) live in Connection
 * manager -> Options -> CarPlay settings (CarPlaySettingsUi).
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.tone;

import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.event.EventDispatcher;
import de.audi.atip.hmi.event.RunnableEvent;
import de.audi.atip.hmi.model.ChoiceModel;
import de.audi.atip.hmi.model.RangeModel;
import de.audi.atip.hmi.view.HMIView;
import de.audi.atip.hmi.view.Screen;
import de.audi.atip.model.ICoreToneModelBank;
import de.audi.atip.model.ToneModelBank;
import de.audi.tghu.tone.hmi.evohigh.ToneScreenFactory;
import de.esolutions.hmi.widgets.audi.base.AbstractScreenWidget;
import de.esolutions.hmi.widgets.audi.base.AbstractWidget;
import de.esolutions.hmi.widgets.audi.base.StringUtility;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.AbstractRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.high.widgets.CompositeRendererHigh;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.InfolineController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.InfolineTimerController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuController;
import de.esolutions.hmi.widgets.audi.evo.widgets.menu.MenuItemController;

public final class SoundControlUi {
    public static final int MODEL_SURROUND = ICoreToneModelBank.TONE_SURROUND_ON_OFF_CHOICE;        // 1000116
    private static final int INDEX_SURROUND = MODEL_SURROUND % 100000;
    public static final int MODEL_SUBWOOFER = ICoreToneModelBank.SUBWOOFER_RANGE;                   // 1000015
    private static final int INDEX_SUBWOOFER = MODEL_SUBWOOFER % 100000;
    public static final int MODEL_AMPLIFIER_VARIANT = ICoreToneModelBank.AMPLIFIER_VARIANT_CHOICE;  // 1000035
    private static final int INDEX_AMPLIFIER_VARIANT = MODEL_AMPLIFIER_VARIANT % 100000;
    public static final int MODEL_VNC = ICoreToneModelBank.DSP_LEVELLING_RANGE;                     // 1000039
    private static final int INDEX_VNC = MODEL_VNC % 100000;
    public static final int MODEL_AUDIOPILOT = ICoreToneModelBank.AUDIOPILOT_CHOICE;                // 1000046
    private static final int INDEX_AUDIOPILOT = MODEL_AUDIOPILOT % 100000;
    public static final int MODEL_THREE_D = ICoreToneModelBank.THREE_D_MODE_CHOICE;                 // 1000152
    private static final int INDEX_THREE_D = MODEL_THREE_D % 100000;

    private static final int SCREEN_SOUND_MAIN = 1000005;
    private static final int SCREEN_SOUND_EFFECTS = 1000006;
    private static final int MODEL_SOUND_FIRST_ROW = 1000018;      // first row of Sound: finds its menu
    private static final int EVENT_SOUND_EFFECTS = 1000012;        // stock submenu row: fonts and arrow
    public static final int EVENT_CARPLAY_SETTINGS = 2500228;      // SMEventConnectivity.RD_CM_OPT_ABOUT_CAR_PLAY
    public static final int TEXT_CARPLAY_SETTINGS = 1001008;       // tone table slot 1008 in lang_data.zip
    private static final int INTERNAL_ID_CARPLAY = 1009911;
    public static final int TEXT_SURROUND_LABEL = 1001006; // tone table slot 1006 in lang_data.zip
    public static final int TEXT_SURROUND_HINT  = 1001007; // tone table slot 1007 in lang_data.zip
    private static final int INTERNAL_ID = 1009910;        // focus-restore key, unique in the menu

    private static volatile int amplifier = -1;
    private static volatile ChoiceModel surroundModel;
    private static volatile ChoiceModel threeDModel;
    private static volatile int savedThreeDMode = -1;
    private static volatile ChoiceModel amplifierVariantModel;
    private static volatile ChoiceModel audioPilotModel;
    private static volatile int lastRawAmplifierVariant;
    private static volatile RangeModel subwooferModel;
    private static volatile RangeModel vncModel;
    private static volatile boolean vncValueReceived;
    private static volatile boolean settingSyntheticVnc;
    private static volatile MenuItemController surroundItem;
    private static volatile MenuItemController surroundLevelItem;
    private static volatile MenuItemController threeDModeItem;
    private static volatile IFrameworkAccess framework;
    private static int surroundTerminal;
    private static boolean surroundGatingApplied;
    /* Sound processing off does not survive a power cycle by itself: the amplifier comes back on and
     * the stock tone app only forwards the command.  The choice is stored (CarPlaySettingsUi) and put
     * back once the amplifier is known; if the amplifier then still reports "on" (it was not ready),
     * it is sent again, at most SURROUND_RESENDS times. */
    private static final int SURROUND_RESENDS = 2;
    private static volatile boolean surroundRestoreStarted;
    private static volatile boolean surroundSelecting;
    private static volatile int surroundResendsLeft;
    private static volatile int threeDResendsLeft;

    private SoundControlUi() {}

    public static void setFramework(IFrameworkAccess fw) {
        if (fw != null) {
            framework = fw;
            restoreSurround();
        }
    }

    public static ToneModelBank newBank() { return new Bank(); }

    public static ToneScreenFactory newFactory(IFrameworkAccess fw) { return new Factory(fw); }

    /** External amplifiers only; unknown (-1) and audio management (0) are not capabilities. */
    public static boolean surroundSupported(int type) {
        return type > 3;
    }

    public static boolean surroundSupported() {
        return surroundSupported(amplifier);
    }

    /**
     * True only on external MOST amplifiers (B&O 4/5, Bose 17/18/19, B&O Adv 21/22/23, ...), which report
     * a 0..0 subwoofer range that can be unlocked to -9..+9. False on internal C674x DSP variants (1..3)
     * and before the amplifier is known (-1 / 0): there the dataset range stays authoritative (issue #94:
     * 8RM Standard Sound is 0x0122 = 3 like 9VD but has no subwoofer and reports 0..0).
     */
    public static boolean subwooferSupported(int type) {
        return type > 3;
    }

    public static boolean subwooferSupported() {
        return subwooferSupported(amplifier);
    }

    /** True on Bose amplifiers (0x160=17, 0x161=18, Porsche Bose=19) whose hardware AudioPilot is a boolean 0..1 checkbox. */
    public static boolean boseAudioPilotAmp(int type) {
        return type == 17 || type == 18 || type == 19;
    }

    public static boolean boseAudioPilotAmp() {
        return boseAudioPilotAmp(amplifier);
    }

    /**
     * True on amplifiers where PosX=3 (SurroundOnOff) does NOT gate 3D in hardware:
     *   - Bose (17, 18, 19): PosX=3 is mis-mapped to SurrVol in BOSE_TRICORE_80000000.bin;
     *     PosX=4 (THREE_D_MODE_CHOICE) switches DSPMde between FDB[55] flat_surround and FDB[57] flat.
     *   - B&O Adv / Bentley Adv / Burmester (21, 22, 23): PosX=3 only zeroes 2D Surround_S_gain (mod[50]);
     *     PosX=4 (THREE_D_MODE_CHOICE) gates the 3D Symphoria upmixer (mod[63]/mod[65]/mod[66]).
     * False on Alpine B&O 16ch / Bentley (4, 5), where PosX=3 (SurroundOnOff=0) forces Row 0
     * (Linear passthrough) in V850 hardware, muting both Surround and 3D while preserving 3DMode in NVRAM.
     */
    public static boolean separateThreeDGatingAmp(int type) {
        return boseAudioPilotAmp(type) || type == 21 || type == 22 || type == 23;
    }

    public static boolean separateThreeDGatingAmp() {
        return separateThreeDGatingAmp(amplifier);
    }

    /** Max rotary level for VNC/GALA (DSP_LEVELLING_RANGE 1000039): 0 on Bose checkbox amps, 24 on B&O Adv / Burmester, 7 on Internal / Alpine B&O. */
    public static int vncMaxLevel(int type) {
        if (boseAudioPilotAmp(type)) return 0;
        if (type == 21 || type == 22 || type == 23) return 24;
        return 7;
    }

    public static int vncMaxLevel() {
        return vncMaxLevel(amplifier);
    }

    /**
     * Factory default VNC / GALA / AudioPilot level from MIB_AudioTable_AU_G22.xml and Bose MAIN.bin:
     *   - Bose (17, 18, 19): 1 (AudioPilot On)
     *   - B&O 3D Adv / Bentley Adv / Burmester (21, 22, 23): 12 (50% of 0..24)
     *   - Internal DSP (1..3) and Alpine B&O / Bentley (4, 5): 2 (from 0..7)
     */
    public static int vncDefaultLevel(int type) {
        if (boseAudioPilotAmp(type)) return 1;
        if (type == 21 || type == 22 || type == 23) return 12;
        return 2;
    }

    public static int vncDefaultLevel() {
        return vncDefaultLevel(amplifier);
    }

    /**
     * Map SOUND_SYSTEM_CHOICE (1000035) so ToneScreenFactory selects the stock widget
     * matching the amplifier's actual VNC / GALA / AudioPilot hardware:
     *   - 1..3: Internal C674x DSP (0x120..0x122) -> menuitemcontroller6 Rotary (0..7)
     *   - 4:    Bose (0x160=17, 0x161=18, Porsche=19) -> menuitemcontroller7 Checkbox (0..1 "AudioPilot")
     *   - 5:    Alpine B&O 16ch / Bentley (0x140=4, 0x141/0x151=5) -> menuitemcontroller8 Rotary (0..7)
     *   - 6:    B&O 3D Adv / Bentley Adv / Burmester (0x181=21, 0x182=22, 23) -> menuitemcontroller9 Rotary (0..24)
     */
    public static int soundSystemChoice(int type, int rawChoice) {
        if (rawChoice <= 0) return rawChoice;
        if (type == 1 || type == 2 || type == 3) return type;
        if (boseAudioPilotAmp(type) || rawChoice == 4 || rawChoice == 8) return 4;
        if (type == 4 || type == 5 || rawChoice == 5 || rawChoice == 9) return 5;
        if (type == 21 || type == 22 || type == 23 || rawChoice == 6 || rawChoice == 7 || rawChoice == 10) return 6;
        return rawChoice;
    }

    public static int soundSystemChoice(int rawChoice) {
        return soundSystemChoice(amplifier, rawChoice);
    }

    /** Called from patched stock ThreeDMode.updateConnectionStatus(slot, status, ?):
     *  neutralize the slot-13 TM-connect reset (dsiSound.setThreeDMode(1)) when savedThreeDMode > 0. */
    public static boolean shouldSuppressThreeDResetOnConnect(int slot) {
        return slot == 13 && savedThreeDMode > 0;
    }

    /** Re-evaluate Amplifier Variant, Subwoofer, and VNC range limits when the active amplifier type is reported. */
    public static void updateAmplifier(int type) {
        amplifier = type;
        try {
            ChoiceModel ampVar = amplifierVariantModel;
            if (ampVar != null && lastRawAmplifierVariant > 0) {
                ampVar.setValue(lastRawAmplifierVariant);
            }
            RangeModel sub = subwooferModel;
            if (sub != null && subwooferSupported(type)
                    && sub.getMinimum() == 0 && sub.getMaximum() == 0) {
                sub.setLimits(-9, 9, 1, 0);   // never narrow: the dataset range is authoritative otherwise
            }
            RangeModel vnc = vncModel;
            if (vnc != null) {
                int vncMax = vncMaxLevel(type);
                vnc.setLimits(0, vncMax, 1, vncMax / 2);
                if (!vncValueReceived && vncMax > 0) {
                    settingSyntheticVnc = true;
                    try {
                        vnc.setValue(vncDefaultLevel(type));
                    } finally {
                        settingSyntheticVnc = false;
                    }
                }
            }
            ChoiceModel ap = audioPilotModel;
            if (ap != null && !vncValueReceived && boseAudioPilotAmp(type)) {
                ap.setValue(1);
            }
        } catch (Throwable t) { /* ignore */ }
        requestSurroundState();
        restoreSurround();
    }

    /** Put a stored "Sound processing off" back, once, when both the model(s), dispatcher,
     *  and amplifier are ready.  Always posts asynchronously via EventDispatcher so stock
     *  SurroundRange/ThreeDMode constructors finish attaching their ChoiceListener first. */
    static void restoreSurround() {
        try {
            if (surroundRestoreStarted || surroundModel == null || !surroundSupported()) return;
            if (separateThreeDGatingAmp() && threeDModel == null) return;
            IFrameworkAccess fw = framework;
            EventDispatcher dispatcher = fw != null && fw.getHMIService() != null ? fw.getHMIService().getEventDispatcher() : null;
            if (dispatcher == null) return;
            surroundRestoreStarted = true;
            if (com.luka.carplay.connectivity.CarPlaySettingsUi.storedSoundProcessing() != 0) return;
            surroundResendsLeft = SURROUND_RESENDS;
            threeDResendsLeft = separateThreeDGatingAmp() ? SURROUND_RESENDS : 0;
            postSurroundOff();
        } catch (Throwable t) { /* the amplifier stays on: the stock state */ }
    }

    /** The same path as the owner's click (the stock listener sends the command), queued on the HMI thread. */
    private static void postSurroundOff() {
        Runnable off = new Runnable() {
            public void run() {
                try {
                    ChoiceModel m = surroundModel;
                    if (m != null && surroundSupported()) m.itemSelected(0, surroundTerminal);
                } catch (Throwable t) { /* ignore */ }
            }
        };
        IFrameworkAccess fw = framework;
        EventDispatcher dispatcher = fw != null && fw.getHMIService() != null ? fw.getHMIService().getEventDispatcher() : null;
        if (dispatcher != null) dispatcher.postEvent(new RunnableEvent(off));
    }

    /** Re-read the latest amplifier on the HMI thread, including after queued callbacks. */
    private static void requestSurroundState() {
        try {
            if (surroundItem == null) return;
            IFrameworkAccess fw = framework;
            if (fw == null || fw.getHMIService() == null) return;
            EventDispatcher dispatcher = fw.getHMIService().getEventDispatcher();
            if (dispatcher == null) return;
            if (dispatcher.isDispatchThread()) {
                syncSurroundLevelEnabled(surroundTerminal);
            } else {
                dispatcher.postEvent(new RunnableEvent(new Runnable() {
                    public void run() { syncSurroundLevelEnabled(surroundTerminal); }
                }));
            }
        } catch (Throwable t) { /* screen construction/conditions also reconcile the state */ }
    }

    private static void applyItemEnabled(MenuItemController item, boolean enabled, boolean suppressDisabledInfoline) {
        if (item == null) return;
        if (suppressDisabledInfoline) {
            item.setInfoLineEnabled(false);
        }
        if (!enabled && !item.isEnabled()) {
            item.setEnabled(true);
        }
        item.setEnabled(enabled);
    }

    static void syncSurroundLevelEnabled(int terminal) {
        try {
            boolean supported = surroundSupported();
            MenuItemController item = surroundItem;
            if (item != null) item.setVisible(supported);
            boolean stockDisabled = Factory.isSurroundLevelDisabledByStock(terminal);
            applyItemEnabled(item, supported && !stockDisabled, true);
            // On an internal/unknown amp leave stock controls alone. If we previously
            // gated them, release that overlay using the current stock condition.
            if (!supported && !surroundGatingApplied) return;
            ChoiceModel m = surroundModel;
            boolean surroundOn = !supported || m == null || m.getValue() != 0;
            boolean subItemsEnabled = surroundOn && !stockDisabled;
            boolean disabledByCheckbox = !surroundOn && !stockDisabled;
            applyItemEnabled(surroundLevelItem, subItemsEnabled, disabledByCheckbox);
            applyItemEnabled(threeDModeItem, subItemsEnabled, disabledByCheckbox);
            surroundGatingApplied = supported;
        } catch (Throwable t) { /* ignore */ }
    }

    static final class Bank extends ToneModelBank {
        protected synchronized void createModel(int i) {
            if (i == INDEX_SURROUND) {
                if (this.models[i] != null) return;
                ChoiceModel m = new ChoiceModel(MODEL_SURROUND) {
                    public void setValue(int value) {
                        super.setValue(value);
                        requestSurroundState();
                        /* a report from the amplifier, not the owner's click */
                        if (!surroundSelecting && value != 0 && surroundRestoreStarted && surroundResendsLeft > 0
                                && com.luka.carplay.connectivity.CarPlaySettingsUi.storedSoundProcessing() == 0) {
                            surroundResendsLeft--;
                            postSurroundOff();
                        }
                    }
                    public void itemSelected(int value, int terminal) {
                        if (!surroundSupported()) return;
                        surroundSelecting = true;
                        try { this.setValue(value); } finally { surroundSelecting = false; }
                        com.luka.carplay.connectivity.CarPlaySettingsUi.storeSoundProcessing(value);
                        if (value != 0) {
                            surroundResendsLeft = 0;      /* the owner wants it on: nothing to put back */
                            threeDResendsLeft = 0;
                        }
                        if (!boseAudioPilotAmp()) {
                            super.itemSelected(value, terminal);
                        }
                        if (separateThreeDGatingAmp()) {
                            ChoiceModel td = threeDModel;
                            if (td != null) {
                                if (value == 0) {
                                    int cur = td.getValue();
                                    if (savedThreeDMode <= 0 && cur > 0) savedThreeDMode = cur;
                                    td.itemSelected(0, terminal);
                                } else {
                                    int restore = boseAudioPilotAmp()
                                        ? (savedThreeDMode > 0 ? savedThreeDMode : 1)
                                        : savedThreeDMode;
                                    if (restore > 0) {
                                        td.itemSelected(restore, terminal);
                                    }
                                }
                            }
                        }
                    }
                };
                m.setValue(1);
                this.models[i] = m;
                surroundModel = m;
                restoreSurround();
                return;
            }
            if (i == INDEX_THREE_D) {
                if (this.models[i] != null) return;
                ChoiceModel m = new ChoiceModel(MODEL_THREE_D) {
                    public void setValue(int value) {
                        ChoiceModel sm = surroundModel;
                        if (surroundSupported() && sm != null && sm.getValue() == 0 && value == 0 && savedThreeDMode > 0) {
                            return;
                        }
                        if (value > 0 || sm == null || sm.getValue() != 0) savedThreeDMode = value;
                        else if (savedThreeDMode < 0) savedThreeDMode = 0;
                        super.setValue(value);
                        /* Bounded boot-restore resend for Bose (17/18/19) and B&O Adv / Burmester (21/22/23)
                         * where THREE_D_MODE_CHOICE (PosX=4) is the hardware gate. */
                        if (!surroundSelecting && value > 0 && separateThreeDGatingAmp()
                                && surroundRestoreStarted && threeDResendsLeft > 0
                                && com.luka.carplay.connectivity.CarPlaySettingsUi.storedSoundProcessing() == 0) {
                            threeDResendsLeft--;
                            postSurroundOff();
                        }
                    }
                };
                this.models[i] = m;
                threeDModel = m;
                restoreSurround();
                return;
            }
            if (i == INDEX_SUBWOOFER) {
                if (this.models[i] != null) return;
                RangeModel m = new RangeModel(MODEL_SUBWOOFER) {
                    public void setLimits(int min, int max, int step) {
                        if (min == 0 && max == 0 && subwooferSupported()) {
                            super.setMedialPosition(0);
                            super.setLimits(-9, 9, step > 0 ? step : 1);
                        } else {
                            super.setLimits(min, max, step);
                        }
                    }
                };
                if (subwooferSupported()) {
                    m.setLimits(-9, 9, 1, 0);
                }
                this.models[i] = m;
                subwooferModel = m;
                return;
            }
            if (i == INDEX_AMPLIFIER_VARIANT) {
                if (this.models[i] != null) return;
                ChoiceModel m = new ChoiceModel(MODEL_AMPLIFIER_VARIANT) {
                    public void setValue(int value) {
                        lastRawAmplifierVariant = value;
                        super.setValue(soundSystemChoice(value));
                    }
                };
                this.models[i] = m;
                amplifierVariantModel = m;
                return;
            }
            if (i == INDEX_VNC) {
                if (this.models[i] != null) return;
                final boolean[] initDone = new boolean[]{false};
                RangeModel m = new RangeModel(MODEL_VNC) {
                    public void setLimits(int min, int max, int step) {
                        int vncMax = vncMaxLevel();
                        if (vncMax > 0) {
                            super.setMedialPosition(vncMax / 2);
                            super.setLimits(0, vncMax, step > 0 ? step : 1);
                        } else {
                            super.setMedialPosition(0);
                            super.setLimits(0, 0, step > 0 ? step : 1);
                        }
                    }
                    public void setValue(int value) {
                        if (initDone[0] && !settingSyntheticVnc) vncValueReceived = true;
                        super.setValue(value);
                    }
                    public void increment(int steps, int terminal) {
                        int max = getMaximum();
                        int cur = getValue();
                        if (cur >= max) return;
                        if (cur + steps > max) steps = max - cur;
                        super.increment(steps, terminal);
                    }
                    public void decrement(int steps, int terminal) {
                        int min = getMinimum();
                        int cur = getValue();
                        if (cur <= min) return;
                        if (cur - steps < min) steps = cur - min;
                        super.decrement(steps, terminal);
                    }
                };
                int vncMax = vncMaxLevel();
                if (vncMax > 0) {
                    m.setLimits(0, vncMax, 1, vncMax / 2);
                    m.setValue(vncDefaultLevel());
                }
                initDone[0] = true;
                this.models[i] = m;
                vncModel = m;
                return;
            }
            if (i == INDEX_AUDIOPILOT) {
                if (this.models[i] != null) return;
                final boolean[] initDone = new boolean[]{false};
                ChoiceModel m = new ChoiceModel(MODEL_AUDIOPILOT) {
                    public void setValue(int value) {
                        if (initDone[0]) vncValueReceived = true;
                        super.setValue(value > 0 ? 1 : 0);
                    }
                };
                if (boseAudioPilotAmp()) {
                    m.setValue(1);
                }
                initDone[0] = true;
                this.models[i] = m;
                audioPilotModel = m;
                return;
            }
            super.createModel(i);
        }
    }

    static final class Factory extends ToneScreenFactory {
        Factory(IFrameworkAccess fw) {
            super(fw);
            setFramework(fw);
        }

        static boolean isSurroundLevelDisabledByStock(int terminal) {
            try {
                return evalCond1000106(terminal);
            } catch (Throwable t) {
                return false;
            }
        }

        protected Screen createScreen(int id, int terminal) {
            Screen s = super.createScreen(id, terminal);
            if (id == SCREEN_SOUND_EFFECTS) {
                try { addSurroundRow(s, terminal); } catch (Throwable t) { /* stock screen unchanged on error */ }
            } else if (id == SCREEN_SOUND_MAIN) {
                try { addCarPlaySettingsRow(s); } catch (Throwable t) { /* stock screen unchanged on error */ }
            }
            return s;
        }

        public void executeCondition(int modelId, int screenId, HMIView[] views, int terminal) {
            super.executeCondition(modelId, screenId, views, terminal);
            if (screenId == SCREEN_SOUND_EFFECTS) {
                syncSurroundLevelEnabled(terminal);
            }
        }

        public String getText(int id) {
            String s = super.getText(id);
            if (s == null || s.length() == 0) {
                if (id == TEXT_SURROUND_LABEL) return "Sound processing";
                if (id == TEXT_SURROUND_HINT) return "Turn off to bypass Surround and 3D processing for direct linear audio";
                if (id == TEXT_CARPLAY_SETTINGS) return "CarPlay settings";
            }
            return s;
        }

        public int getTextStatus(int id) {
            int st = super.getTextStatus(id);
            if (st == 0 && (id == TEXT_SURROUND_LABEL || id == TEXT_SURROUND_HINT || id == TEXT_CARPLAY_SETTINGS)) {
                return 8;
            }
            return st;
        }

        /** A submenu row with no model: nothing to register in the screen's views. */
        private static void addCarPlaySettingsRow(Screen s) {
            HMIView[] first = ((AbstractScreenWidget) s).findViews(MODEL_SOUND_FIRST_ROW);
            AbstractWidget parent = ((MenuItemController) first[0]).getParent();
            if (!(parent instanceof MenuController)) return;
            MenuController menu = (MenuController) parent;
            MenuItemController ref = null;
            java.util.List children = menu.getChildren();
            for (int i = 0; i < children.size(); i++) {
                Object c = children.get(i);
                if (c instanceof MenuItemController && ((MenuItemController) c).getEvent() == EVENT_SOUND_EFFECTS) {
                    ref = (MenuItemController) c;
                }
            }
            if (ref == null) return;

            MenuItemController item = new MenuItemController();
            CompositeRendererHigh r = new CompositeRendererHigh(item);
            item.setRenderer(r);
            item.setBitmaps(ref.getBitmapIndices());
            r.setFonts(((AbstractRendererHigh) ref.getRenderer()).getFonts());
            item.setEvent(EVENT_CARPLAY_SETTINGS);
            item.setLabelId(TEXT_CARPLAY_SETTINGS);
            item.setGlassplateInsetsBottom(6);
            item.setGlassplateInsetsTop(7);
            item.setInternalID(INTERNAL_ID_CARPLAY);
            item.setType(MenuItemController.TYPE_SUBMENU);
            item.setWidgetID(ref.getWidgetID());
            // after the last row: the menu's decorations (glassplate, cursor, scrollbar, icon) are not rows
            int last = -1;
            for (int i = 0; i < children.size(); i++) {
                if (children.get(i) instanceof MenuItemController) last = i;
            }
            menu.addWithPosition(item, last + 1);
        }

        private static void addSurroundRow(Screen s, int terminal) {
            surroundTerminal = terminal;
            surroundGatingApplied = false;
            surroundItem = null;
            surroundLevelItem = null;
            threeDModeItem = null;
            AbstractScreenWidget screen = (AbstractScreenWidget) s;
            HMIView[] refViews = screen.findViews(ICoreToneModelBank.THREE_D_MODE_CHOICE);
            MenuItemController ref = (MenuItemController) refViews[0];
            threeDModeItem = ref;
            AbstractWidget parent = ref.getParent();
            if (!(parent instanceof MenuController)) return;
            MenuController menu = (MenuController) parent;

            HMIView[] surrViews = screen.findViews(ICoreToneModelBank.DSP_SOURROUND_RANGE);
            if (surrViews != null && surrViews.length > 0 && surrViews[0] instanceof MenuItemController) {
                surroundLevelItem = (MenuItemController) surrViews[0];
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
            r.setFonts(((AbstractRendererHigh) ref.getRenderer()).getFonts());
            item.setModelID(MODEL_SURROUND);
            item.setMapping(new int[][]{{0}, {1}});
            item.setLabelId(TEXT_SURROUND_LABEL);
            item.setInfolineTextIdEnabled(TEXT_SURROUND_HINT);
            item.setHasInfolineDisclaimer(false);
            item.setGlassplateInsetsBottom(6);
            item.setGlassplateInsetsTop(7);
            item.setInternalID(INTERNAL_ID);
            item.setType(MenuItemController.TYPE_CHECKBOX);
            item.setWidgetID(1);
            // Keep bindings stable when detection arrives after the screen was built.
            item.setVisible(surroundSupported());
            item.setEnabled(false);

            // Views first: if this throws, the menu is untouched.
            int[] ids = screen.getViewIDs();
            HMIView[][] views = new HMIView[ids.length + 1][];
            int[] nids = new int[ids.length + 1];
            int o = 0;
            boolean placed = false;
            for (int k = 0; k < ids.length; k++) {      // findViews() binary-searches: keep ids sorted
                if (!placed && ids[k] > MODEL_SURROUND) {
                    nids[o] = MODEL_SURROUND;
                    views[o++] = new HMIView[]{item};
                    placed = true;
                }
                nids[o] = ids[k];
                views[o++] = screen.findViews(ids[k]);
            }
            if (!placed) {
                nids[o] = MODEL_SURROUND;
                views[o] = new HMIView[]{item};
            }
            screen.setViews(nids, views);

            int pos = 1;
            if (surroundLevelItem != null) {
                int idx = menu.getChildren().indexOf(surroundLevelItem);
                if (idx >= 0) pos = idx;
            }
            menu.addWithPosition(item, pos);
            surroundItem = item;
            syncSurroundLevelEnabled(terminal);
        }
    }
}
