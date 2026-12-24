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

import com.luka.carplay.connectivity.CarPlaySettingsUi;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.hmi.event.EventDispatcher;
import de.audi.atip.hmi.event.KeyEvent;
import de.audi.atip.hmi.event.RunnableEvent;
import de.audi.atip.hmi.model.ChoiceModel;
import de.audi.atip.hmi.model.HMIModel;
import de.audi.atip.hmi.model.RangeModel;
import de.audi.atip.hmi.model.listener.DefaultChoiceListener;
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
    public static final int MODEL_SURROUND_LEVEL = ICoreToneModelBank.DSP_SOURROUND_RANGE;          // 1000040
    private static final int INDEX_SURROUND_LEVEL = MODEL_SURROUND_LEVEL % 100000;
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

    /* Per-source Sound processing profile UI models (Tone module 10, indices 900..914). */
    public static final int MODEL_GEN_SOUND_PROC = 1000900;
    public static final int MODEL_GEN_SURROUND   = 1000901;
    public static final int MODEL_GEN_THREE_D    = 1000902;
    public static final int MODEL_CP20_UPMIX     = 1000903;
    public static final int MODEL_CP20_SURROUND  = 1000904;
    public static final int MODEL_CP20_HEIGHT    = 1000905;
    public static final int MODEL_CP51_SURROUND  = 1000906;
    public static final int MODEL_CP51_HEIGHT    = 1000907;
    public static final int MODEL_CP512_HBM      = 1000908;
    public static final int MODEL_CP20_CENTRE    = 1000909;
    public static final int MODEL_CP20_REAR      = 1000910;
    public static final int MODEL_CP51_CENTRE    = 1000911;
    public static final int MODEL_CP51_REAR      = 1000912;
    public static final int MODEL_CP512_CENTRE   = 1000913;
    public static final int MODEL_CP512_REAR     = 1000914;
    public static final int MODEL_CP51_CM        = 1000915;
    public static final int MODEL_CP512_CM       = 1000916;
    private static final int INDEX_GEN_SOUND_PROC = MODEL_GEN_SOUND_PROC % 100000;
    private static final int INDEX_GEN_SURROUND   = MODEL_GEN_SURROUND % 100000;
    private static final int INDEX_GEN_THREE_D    = MODEL_GEN_THREE_D % 100000;
    private static final int INDEX_CP20_UPMIX     = MODEL_CP20_UPMIX % 100000;
    private static final int INDEX_CP20_SURROUND  = MODEL_CP20_SURROUND % 100000;
    private static final int INDEX_CP20_HEIGHT    = MODEL_CP20_HEIGHT % 100000;
    private static final int INDEX_CP51_SURROUND  = MODEL_CP51_SURROUND % 100000;
    private static final int INDEX_CP51_HEIGHT    = MODEL_CP51_HEIGHT % 100000;
    private static final int INDEX_CP512_HBM      = MODEL_CP512_HBM % 100000;
    private static final int INDEX_CP20_CENTRE    = MODEL_CP20_CENTRE % 100000;
    private static final int INDEX_CP20_REAR      = MODEL_CP20_REAR % 100000;
    private static final int INDEX_CP51_CENTRE    = MODEL_CP51_CENTRE % 100000;
    private static final int INDEX_CP51_REAR      = MODEL_CP51_REAR % 100000;
    private static final int INDEX_CP512_CENTRE   = MODEL_CP512_CENTRE % 100000;
    private static final int INDEX_CP512_REAR     = MODEL_CP512_REAR % 100000;
    private static final int INDEX_CP51_CM        = MODEL_CP51_CM % 100000;
    private static final int INDEX_CP512_CM       = MODEL_CP512_CM % 100000;

    private static final int SCREEN_SOUND_MAIN = 1000005;
    private static final int SCREEN_SOUND_EFFECTS = 1000006;
    private static final int SCREEN_WC_MAIN = 1000068;
    private static final int MODEL_SOUND_FIRST_ROW = 1000018;      // first row of Sound: finds its menu
    private static final int EVENT_SOUND_EFFECTS = 1000012;        // stock submenu row: fonts and arrow
    public static final int EVENT_CARPLAY_SETTINGS = 2500228;      // SMEventConnectivity.RD_CM_OPT_ABOUT_CAR_PLAY
    public static final int TEXT_CARPLAY_SETTINGS = 1001008;       // tone table slot 1008 in lang_data.zip
    private static final int INTERNAL_ID_CARPLAY = 1009911;
    private static final int INTERNAL_ID_WIRED_REMINDER = 1009912;
    private static final int TEXT_WIRED_REMINDER_ONLY = 2501596;      // CarPlaySettingsUi.TEXT_WIRED_REMINDER_ONLY
    private static final int TEXT_WIRED_REMINDER_ONLY_HINT = 2501597; // CarPlaySettingsUi.TEXT_WIRED_REMINDER_ONLY_HINT
    public static final int TEXT_SURROUND_LABEL = 1001006; // tone table slot 1006 in lang_data.zip
    public static final int TEXT_SURROUND_HINT  = 1001007; // tone table slot 1007 in lang_data.zip
    private static final int INTERNAL_ID = 1009910;        // focus-restore key, unique in the menu

    private static volatile int amplifier = -1;
    private static volatile ChoiceModel surroundModel;
    private static volatile RangeModel surroundLevelModel;
    private static volatile ChoiceModel threeDModel;
    private static volatile ChoiceModel genSoundProcModel;
    private static volatile RangeModel genSurroundModel;
    private static volatile ChoiceModel genThreeDModel;
    private static volatile ChoiceModel cp20UpmixModel;
    private static volatile RangeModel cp20SurroundModel;
    private static volatile ChoiceModel cp20HeightModel;
    private static volatile RangeModel cp51SurroundModel;
    private static volatile ChoiceModel cp51HeightModel;
    private static volatile ChoiceModel cp512HbmModel;
    private static volatile ChoiceModel cp51CmModel;
    private static volatile ChoiceModel cp512CmModel;
    private static volatile ChoiceModel cp20CentreModel;
    private static volatile ChoiceModel cp20RearModel;
    private static volatile ChoiceModel cp51CentreModel;
    private static volatile ChoiceModel cp51RearModel;
    private static volatile ChoiceModel cp512CentreModel;
    private static volatile ChoiceModel cp512RearModel;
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
    private static volatile SoundProcessingMenu soundProcMenu;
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
            SoundProcessingProfiles.setFramework(fw);
            restoreSurround();
        }
    }

    public static IFrameworkAccess getFramework() {
        return framework;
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
     *  neutralize the slot-13 TM-connect reset (dsiSound.setThreeDMode(1)) when savedThreeDMode > 0
     *  or when SoundProcessingProfiles owns an active CarPlay / non-Off 3D state. */
    public static boolean shouldSuppressThreeDResetOnConnect(int slot) {
        return slot == 13 && (savedThreeDMode > 0 || SoundProcessingProfiles.shouldSuppressThreeDResetOnConnect());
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
        if (surroundSupported(type)) {
            SoundProcessingProfiles.onAmplifierReady();
        }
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
            if (SoundProcessingProfiles.getActiveProfile() != SoundProcessingProfiles.PROFILE_GENERAL) return;
            if (CarPlaySettingsUi.storedSoundProcessing() != 0) return;
            surroundResendsLeft = SURROUND_RESENDS;
            threeDResendsLeft = separateThreeDGatingAmp() ? SURROUND_RESENDS : 0;
            postSurroundOff();
        } catch (Throwable t) { /* the amplifier stays on: the stock state */ }
    }

    /* ---- Profile-driven amplifier control (HMI thread, called by SoundProcessingProfiles) ---- */

    static void cancelBootSurroundRestore() {
        surroundResendsLeft = 0;
        threeDResendsLeft = 0;
    }

    static void applySurroundOnOffFromProfile(boolean on) {
        if (!surroundSupported()) return;
        surroundResendsLeft = 0;
        threeDResendsLeft = 0;
        ChoiceModel m = surroundModel;
        if (m != null) {
            m.itemSelected(on ? 1 : 0, surroundTerminal);
        }
    }

    static int getAmpSurroundLevelValue() {
        RangeModel m = surroundLevelModel;
        return m != null ? m.getValue() : SoundProcessingProfiles.getSurroundMin();
    }

    static void applySurroundLevelDeltaFromProfile(int delta) {
        if (!surroundSupported() || delta == 0) return;
        RangeModel m = surroundLevelModel;
        if (m == null) return;
        if (delta > 0) {
            m.increment(delta, surroundTerminal);
        } else {
            m.decrement(-delta, surroundTerminal);
        }
    }

    static void applyThreeDModeFromProfile(int mode) {
        if (!surroundSupported()) return;
        ChoiceModel td = threeDModel;
        if (td == null) return;
        savedThreeDMode = mode;
        td.itemSelected(mode, surroundTerminal);
    }

    static int medialForSurroundRange(int min, int max) {
        return (min < 0 && max > 0) ? 0 : min;
    }

    private static void syncRangeModel(RangeModel m, int min, int max, int med, int value) {
        if (m == null) return;
        if (m.getMinimum() != min || m.getMaximum() != max || m.getMedialPosition() != med) {
            m.setLimits(min, max, 1, med);
        }
        m.setValue(value);
    }

    static RangeModel getProfileSurroundModel(int modelId) {
        RangeModel m = null;
        if (modelId == MODEL_GEN_SURROUND) m = genSurroundModel;
        else if (modelId == MODEL_CP20_SURROUND) m = cp20SurroundModel;
        else if (modelId == MODEL_CP51_SURROUND) m = cp51SurroundModel;
        if (m != null) return m;
        try {
            IFrameworkAccess fw = framework;
            if (fw != null && fw.getHMIService() != null) {
                HMIModel loaded = fw.getHMIService().getModel(modelId);
                if (loaded instanceof RangeModel) return (RangeModel) loaded;
            }
        } catch (Throwable ignored) {}
        return null;
    }

    private static int getProfileSurroundSetting(int profile) {
        if (profile == SoundProcessingProfiles.PROFILE_CP_2_0) return SoundProcessingProfiles.getCp20Surround();
        if (profile == SoundProcessingProfiles.PROFILE_CP_5_1) return SoundProcessingProfiles.getCp51Surround();
        return SoundProcessingProfiles.getGeneralSurround();
    }

    private static void applyProfileSurroundSetting(int profile, int rawValue) {
        if (profile == SoundProcessingProfiles.PROFILE_CP_2_0) {
            SoundProcessingProfiles.setCp20Surround(rawValue);
        } else if (profile == SoundProcessingProfiles.PROFILE_CP_5_1) {
            SoundProcessingProfiles.setCp51Surround(rawValue);
        } else {
            SoundProcessingProfiles.setGeneralSurround(rawValue);
        }
    }

    private static RangeModel createProfileSurroundRangeModel(int modelId, final int profile) {
        RangeModel m = new RangeModel(modelId) {
            public void increment(int steps, int terminal) {
                if (!surroundSupported()) return;
                int step = steps > 0 ? steps : 1;
                int cur = getValue();
                int max = getMaximum();
                int next = cur + step;
                if (next > max) next = max;
                if (next == cur) return;
                setValue(next);
                applyProfileSurroundSetting(profile, next);
            }
            public void decrement(int steps, int terminal) {
                if (!surroundSupported()) return;
                int step = steps > 0 ? steps : 1;
                int cur = getValue();
                int min = getMinimum();
                int next = cur - step;
                if (next < min) next = min;
                if (next == cur) return;
                setValue(next);
                applyProfileSurroundSetting(profile, next);
            }
        };
        int min = SoundProcessingProfiles.getSurroundMin();
        int max = SoundProcessingProfiles.getSurroundMax();
        m.setLimits(min, max, 1, medialForSurroundRange(min, max));
        m.setValue(getProfileSurroundSetting(profile));
        return m;
    }

    static void syncProfileModelsFromState() {
        try {
            ChoiceModel m;
            int sMin = SoundProcessingProfiles.getSurroundMin();
            int sMax = SoundProcessingProfiles.getSurroundMax();
            int sMed = medialForSurroundRange(sMin, sMax);
            if ((m = genSoundProcModel) != null) m.setValue(SoundProcessingProfiles.getGeneralSoundProcessing());
            syncRangeModel(genSurroundModel, sMin, sMax, sMed, SoundProcessingProfiles.getGeneralSurround());
            if ((m = genThreeDModel) != null) m.setValue(SoundProcessingProfiles.getGeneralThreeD());
            if ((m = cp20UpmixModel) != null) m.setValue(CarPlaySettingsUi.levelToChoice(SoundProcessingProfiles.getCp20Upmix()));
            syncRangeModel(cp20SurroundModel, sMin, sMax, sMed, SoundProcessingProfiles.getCp20Surround());
            if ((m = cp20HeightModel) != null) m.setValue(SoundProcessingProfiles.getCp20Height());
            syncRangeModel(cp51SurroundModel, sMin, sMax, sMed, SoundProcessingProfiles.getCp51Surround());
            if ((m = cp51HeightModel) != null) m.setValue(SoundProcessingProfiles.getCp51Height());
            if ((m = cp512HbmModel) != null) m.setValue(SoundProcessingProfiles.getCp512HeightBassMgmt());
            if ((m = cp51CmModel) != null) m.setValue(SoundProcessingProfiles.getCentreManagement(false));
            if ((m = cp512CmModel) != null) m.setValue(SoundProcessingProfiles.getCentreManagement(true));
            if ((m = cp20CentreModel) != null) m.setValue(SoundProcessingProfiles.getCp20Centre());
            if ((m = cp20RearModel) != null) m.setValue(SoundProcessingProfiles.getCp20Rear());
            if ((m = cp51CentreModel) != null) m.setValue(SoundProcessingProfiles.getCp51Centre());
            if ((m = cp51RearModel) != null) m.setValue(SoundProcessingProfiles.getCp51Rear());
            if ((m = cp512CentreModel) != null) m.setValue(SoundProcessingProfiles.getCp512Centre());
            if ((m = cp512RearModel) != null) m.setValue(SoundProcessingProfiles.getCp512Rear());
        } catch (Throwable ignored) {}
    }

    static void syncSoundEffectsRootVisibility() {
        syncSurroundLevelEnabled(surroundTerminal);
    }

    static void registerScreenView(AbstractScreenWidget screen, int modelId, HMIView item) {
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

    /** The same path as the owner's click (the stock listener sends the command), queued on the HMI thread. */
    private static void postSurroundOff() {
        Runnable off = new Runnable() {
            public void run() {
                try {
                    if (SoundProcessingProfiles.getActiveProfile() != SoundProcessingProfiles.PROFILE_GENERAL) {
                        cancelBootSurroundRestore();
                        return;
                    }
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
            SoundProcessingMenu nav = soundProcMenu;
            if (nav != null && nav.getPage() != SoundProcessingMenu.PAGE_EFFECTS) {
                nav.syncCurrentPageEnabledStates();
                return;
            }
            boolean supported = surroundSupported();
            MenuItemController item = surroundItem;
            if (item != null) item.setVisible(supported);
            boolean stockDisabled = Factory.isSurroundLevelDisabledByStock(terminal);
            applyItemEnabled(item, supported && !stockDisabled, true);
            // On an internal/unknown amp leave stock controls alone. If we previously
            // hid them behind the Sound processing submenu, restore them using the
            // current stock condition.
            if (!supported && !surroundGatingApplied) return;
            if (supported) {
                if (surroundLevelItem != null) surroundLevelItem.setVisible(false);
                if (threeDModeItem != null) threeDModeItem.setVisible(false);
                surroundGatingApplied = true;
            } else {
                if (surroundLevelItem != null) surroundLevelItem.setVisible(true);
                if (threeDModeItem != null) threeDModeItem.setVisible(true);
                applyItemEnabled(surroundLevelItem, !stockDisabled, false);
                applyItemEnabled(threeDModeItem, !stockDisabled, false);
                surroundGatingApplied = false;
            }
        } catch (Throwable t) { /* ignore */ }
    }

    static final class Bank extends ToneModelBank {
        private static final int[] EXTRA_MODELS = new int[]{
            MODEL_GEN_SOUND_PROC, MODEL_GEN_SURROUND, MODEL_GEN_THREE_D,
            MODEL_CP20_UPMIX, MODEL_CP20_SURROUND, MODEL_CP20_HEIGHT,
            MODEL_CP51_SURROUND, MODEL_CP51_HEIGHT, MODEL_CP512_HBM,
            MODEL_CP20_CENTRE, MODEL_CP20_REAR,
            MODEL_CP51_CENTRE, MODEL_CP51_REAR,
            MODEL_CP512_CENTRE, MODEL_CP512_REAR, MODEL_CP51_CM, MODEL_CP512_CM
        };

        Bank() {
            int need = INDEX_CP512_CM + 1;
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
            if (i == INDEX_SURROUND) {
                if (this.models[i] != null) return;
                ChoiceModel m = new ChoiceModel(MODEL_SURROUND) {
                    public void setValue(int value) {
                        super.setValue(value);
                        if (!surroundSelecting) {
                            SoundProcessingProfiles.onAmpSurroundOnReported(value);
                        }
                        requestSurroundState();
                        /* a report from the amplifier, not the owner's click */
                        if (!surroundSelecting && !SoundProcessingProfiles.isApplyingToAmp()
                                && SoundProcessingProfiles.getActiveProfile() == SoundProcessingProfiles.PROFILE_GENERAL
                                && value != 0 && surroundRestoreStarted && surroundResendsLeft > 0
                                && CarPlaySettingsUi.storedSoundProcessing() == 0) {
                            surroundResendsLeft--;
                            postSurroundOff();
                        }
                    }
                    public void itemSelected(int value, int terminal) {
                        if (!surroundSupported()) return;
                        boolean fromProfile = SoundProcessingProfiles.isApplyingToAmp();
                        surroundSelecting = true;
                        try { this.setValue(value); } finally { surroundSelecting = false; }
                        if (!fromProfile) {
                            CarPlaySettingsUi.storeSoundProcessing(value);
                            SoundProcessingProfiles.syncGeneralSoundProcessingFromLegacy(value);
                        }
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
                                } else if (!fromProfile) {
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
            if (i == INDEX_SURROUND_LEVEL) {
                if (this.models[i] != null) return;
                RangeModel m = new RangeModel(MODEL_SURROUND_LEVEL) {
                    public void setLimits(int min, int max, int step) {
                        super.setLimits(min, max, step);
                        SoundProcessingProfiles.onAmpSurroundLimitsReported(min, max);
                    }
                    public void setValue(int value) {
                        super.setValue(value);
                        SoundProcessingProfiles.onAmpSurroundLevelReported(value);
                    }
                };
                this.models[i] = m;
                surroundLevelModel = m;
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
                        SoundProcessingProfiles.onAmpThreeDReported(value);
                        /* Bounded boot-restore resend for Bose (17/18/19) and B&O Adv / Burmester (21/22/23)
                         * where THREE_D_MODE_CHOICE (PosX=4) is the hardware gate. */
                        if (!surroundSelecting && !SoundProcessingProfiles.isApplyingToAmp()
                                && SoundProcessingProfiles.getActiveProfile() == SoundProcessingProfiles.PROFILE_GENERAL
                                && value > 0 && separateThreeDGatingAmp()
                                && surroundRestoreStarted && threeDResendsLeft > 0
                                && CarPlaySettingsUi.storedSoundProcessing() == 0) {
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
            if (i == INDEX_GEN_SOUND_PROC) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_GEN_SOUND_PROC);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            if (!surroundSupported()) return;
                            int v = value != 0 ? 1 : 0;
                            m.setValue(v);
                            SoundProcessingProfiles.setGeneralSoundProcessing(v);
                        } catch (Throwable ignored) {}
                    }
                });
                m.setValue(SoundProcessingProfiles.getGeneralSoundProcessing());
                this.models[i] = m;
                genSoundProcModel = m;
                return;
            }
            if (i == INDEX_GEN_SURROUND) {
                if (this.models[i] != null) return;
                RangeModel m = createProfileSurroundRangeModel(
                    MODEL_GEN_SURROUND, SoundProcessingProfiles.PROFILE_GENERAL);
                this.models[i] = m;
                genSurroundModel = m;
                return;
            }
            if (i == INDEX_GEN_THREE_D) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_GEN_THREE_D);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            if (!surroundSupported()) return;
                            m.setValue(value);
                            SoundProcessingProfiles.setGeneralThreeD(value);
                        } catch (Throwable ignored) {}
                    }
                });
                m.setValue(SoundProcessingProfiles.getGeneralThreeD());
                this.models[i] = m;
                genThreeDModel = m;
                return;
            }
            if (i == INDEX_CP20_UPMIX) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_CP20_UPMIX);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            if (!surroundSupported()) return;
                            int level = CarPlaySettingsUi.choiceToLevel(value);
                            m.setValue(CarPlaySettingsUi.levelToChoice(level));
                            SoundProcessingProfiles.setCp20Upmix(level);
                        } catch (Throwable ignored) {}
                    }
                });
                m.setValue(CarPlaySettingsUi.levelToChoice(SoundProcessingProfiles.getCp20Upmix()));
                this.models[i] = m;
                cp20UpmixModel = m;
                return;
            }
            if (i == INDEX_CP20_SURROUND) {
                if (this.models[i] != null) return;
                RangeModel m = createProfileSurroundRangeModel(
                    MODEL_CP20_SURROUND, SoundProcessingProfiles.PROFILE_CP_2_0);
                this.models[i] = m;
                cp20SurroundModel = m;
                return;
            }
            if (i == INDEX_CP20_HEIGHT) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_CP20_HEIGHT);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            if (!surroundSupported()) return;
                            m.setValue(value);
                            SoundProcessingProfiles.setCp20Height(value);
                        } catch (Throwable ignored) {}
                    }
                });
                m.setValue(SoundProcessingProfiles.getCp20Height());
                this.models[i] = m;
                cp20HeightModel = m;
                return;
            }
            if (i == INDEX_CP51_SURROUND) {
                if (this.models[i] != null) return;
                RangeModel m = createProfileSurroundRangeModel(
                    MODEL_CP51_SURROUND, SoundProcessingProfiles.PROFILE_CP_5_1);
                this.models[i] = m;
                cp51SurroundModel = m;
                return;
            }
            if (i == INDEX_CP51_HEIGHT) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_CP51_HEIGHT);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            if (!surroundSupported()) return;
                            m.setValue(value);
                            SoundProcessingProfiles.setCp51Height(value);
                        } catch (Throwable ignored) {}
                    }
                });
                m.setValue(SoundProcessingProfiles.getCp51Height());
                this.models[i] = m;
                cp51HeightModel = m;
                return;
            }
            if (i == INDEX_CP51_CM || i == INDEX_CP512_CM) {
                if (this.models[i] != null) return;
                final boolean native512 = i == INDEX_CP512_CM;
                final ChoiceModel m = new ChoiceModel(native512 ? MODEL_CP512_CM : MODEL_CP51_CM);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            if (!surroundSupported() || !SoundProcessingProfiles.isAmp512()) return;
                            int v = value != 0 ? 1 : 0;
                            m.setValue(v);
                            SoundProcessingProfiles.setCentreManagement(native512, v);
                        } catch (Throwable ignored) {}
                    }
                });
                m.setValue(SoundProcessingProfiles.getCentreManagement(native512));
                this.models[i] = m;
                if (native512) cp512CmModel = m;
                else cp51CmModel = m;
                return;
            }
            if (i == INDEX_CP512_HBM) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_CP512_HBM);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            if (!surroundSupported()) return;
                            int v = value != 0 ? 1 : 0;
                            m.setValue(v);
                            SoundProcessingProfiles.setCp512HeightBassMgmt(v);
                        } catch (Throwable ignored) {}
                    }
                });
                m.setValue(SoundProcessingProfiles.getCp512HeightBassMgmt());
                this.models[i] = m;
                cp512HbmModel = m;
                return;
            }
            if (i == INDEX_CP20_CENTRE) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_CP20_CENTRE);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            if (!surroundSupported()) return;
                            m.setValue(value);
                            SoundProcessingProfiles.setCp20Centre(value);
                        } catch (Throwable ignored) {}
                    }
                });
                m.setValue(SoundProcessingProfiles.getCp20Centre());
                this.models[i] = m;
                cp20CentreModel = m;
                return;
            }
            if (i == INDEX_CP20_REAR) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_CP20_REAR);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            if (!surroundSupported()) return;
                            m.setValue(value);
                            SoundProcessingProfiles.setCp20Rear(value);
                        } catch (Throwable ignored) {}
                    }
                });
                m.setValue(SoundProcessingProfiles.getCp20Rear());
                this.models[i] = m;
                cp20RearModel = m;
                return;
            }
            if (i == INDEX_CP51_CENTRE) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_CP51_CENTRE);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            if (!surroundSupported()) return;
                            m.setValue(value);
                            SoundProcessingProfiles.setCp51Centre(value);
                        } catch (Throwable ignored) {}
                    }
                });
                m.setValue(SoundProcessingProfiles.getCp51Centre());
                this.models[i] = m;
                cp51CentreModel = m;
                return;
            }
            if (i == INDEX_CP51_REAR) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_CP51_REAR);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            if (!surroundSupported()) return;
                            m.setValue(value);
                            SoundProcessingProfiles.setCp51Rear(value);
                        } catch (Throwable ignored) {}
                    }
                });
                m.setValue(SoundProcessingProfiles.getCp51Rear());
                this.models[i] = m;
                cp51RearModel = m;
                return;
            }
            if (i == INDEX_CP512_CENTRE) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_CP512_CENTRE);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            if (!surroundSupported()) return;
                            m.setValue(value);
                            SoundProcessingProfiles.setCp512Centre(value);
                        } catch (Throwable ignored) {}
                    }
                });
                m.setValue(SoundProcessingProfiles.getCp512Centre());
                this.models[i] = m;
                cp512CentreModel = m;
                return;
            }
            if (i == INDEX_CP512_REAR) {
                if (this.models[i] != null) return;
                final ChoiceModel m = new ChoiceModel(MODEL_CP512_REAR);
                m.setChoiceListener(new DefaultChoiceListener() {
                    public void itemSelected(int id, int value, int unused, int terminal) {
                        try {
                            if (!surroundSupported()) return;
                            m.setValue(value);
                            SoundProcessingProfiles.setCp512Rear(value);
                        } catch (Throwable ignored) {}
                    }
                });
                m.setValue(SoundProcessingProfiles.getCp512Rear());
                this.models[i] = m;
                cp512RearModel = m;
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
            } else if (id == SCREEN_WC_MAIN) {
                try {
                    CarPlaySettingsUi.attachWiredReminderRow(s, this.getFramework(), terminal, INTERNAL_ID_WIRED_REMINDER);
                } catch (Throwable t) { /* stock screen unchanged on error */ }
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
            if (id == TEXT_WIRED_REMINDER_ONLY || id == TEXT_WIRED_REMINDER_ONLY_HINT) {
                try {
                    return CarPlaySettingsUi.resolveWiredReminderText(id);
                } catch (Throwable t) { /* fall through to stock */ }
            }
            String s = super.getText(id);
            if (s == null || s.length() == 0) {
                if (SoundProcessingMenu.handlesText(id)) return SoundProcessingMenu.getText(id);
                if (id == TEXT_SURROUND_LABEL) return "Sound processing";
                if (id == TEXT_SURROUND_HINT) return "Configure Sound processing profiles for General and CarPlay";
                if (id == TEXT_CARPLAY_SETTINGS) return "CarPlay settings";
            }
            return s;
        }

        public int getTextStatus(int id) {
            if (id == TEXT_WIRED_REMINDER_ONLY || id == TEXT_WIRED_REMINDER_ONLY_HINT) {
                return 8;
            }
            int st = super.getTextStatus(id);
            if (st == 0 && (SoundProcessingMenu.handlesText(id)
                    || id == TEXT_SURROUND_LABEL || id == TEXT_SURROUND_HINT || id == TEXT_CARPLAY_SETTINGS)) {
                return 8;
            }
            return st;
        }

        public String getAltText(int id) {
            String s = super.getAltText(id);
            if (s == null || s.length() == 0) {
                return getText(id);
            }
            return s;
        }

        public int getAltTextStatus(int id) {
            int st = super.getAltTextStatus(id);
            return st != 0 ? st : getTextStatus(id);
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

            MenuItemController item = new MenuItemController() {
                public void keyPressed(KeyEvent keyEvent) {
                    if (keyEvent != null && !keyEvent.isConsumed()
                            && keyEvent.getKeyCode() == 17 && isEnabled()) {
                        CarPlaySettingsUi.markEnteredFromTone();
                    }
                    super.keyPressed(keyEvent);
                }
            };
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

        private void addSurroundRow(Screen s, int terminal) {
            surroundTerminal = terminal;
            surroundGatingApplied = false;
            surroundItem = null;
            surroundLevelItem = null;
            threeDModeItem = null;
            soundProcMenu = null;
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

            IFrameworkAccess fw = this.getFramework();
            if (fw == null) fw = framework;
            SoundProcessingMenu nav = new SoundProcessingMenu(
                fw, screen, menu, terminal, surroundLevelItem, threeDModeItem);
            MenuItemController item = nav.createEntryItem();
            // Keep menu structure stable when detection arrives after the screen was built.
            item.setVisible(surroundSupported());
            item.setEnabled(false);

            int pos = 1;
            if (surroundLevelItem != null) {
                int idx = menu.getChildren().indexOf(surroundLevelItem);
                if (idx >= 0) pos = idx;
            }
            menu.addWithPosition(item, pos);
            soundProcMenu = nav;
            surroundItem = item;
            syncSurroundLevelEnabled(terminal);
        }
    }
}
