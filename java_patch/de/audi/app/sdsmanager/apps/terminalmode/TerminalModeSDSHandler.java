/*
 * Replaces the stock TerminalModeSDSHandler (byte-identical on MU1316, MU1329 and MU1003):
 * reports actual active terminal-mode speech and drives the Virtual Cockpit BAP SDS state
 * (14 = external SDS active, 6 = deactivated) when CarPlay Siri starts and stops.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package de.audi.app.sdsmanager.apps.terminalmode;

import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.framework.Log;
import de.audi.app.sdsmanager.common.Logger;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.interapp.combi.bap.audio.CombiBAPServiceSDS;
import de.audi.atip.interapp.terminalmode.DefaultTerminalModeUpdateListener;
import de.audi.atip.interapp.terminalmode.TerminalModeAppState;
import de.audi.atip.interapp.terminalmode.TerminalModeDevice;
import de.audi.atip.log.LogChannel;
import org.osgi.framework.BundleContext;
import org.osgi.framework.ServiceReference;

public class TerminalModeSDSHandler extends DefaultTerminalModeUpdateListener implements ITerminalModeSDSHandler {
    private static final int COMBI_SDS_DEACTIVATED = 6;
    private static final int COMBI_SDS_EXTERNAL_ACTIVE = 14;
    private static final byte PTT_BLOCKER_EXTERNAL_SDS = 5;
    private static final int SDS_KEY_PTT = 1400001;
    private static final int SDS_KEY_PTT_LONG = 1400002;
    private static final int SDS_KEY_PTT_DOUBLE = 1400003;
    private static final int SDS_KEY_PTT_OFF = 1400004;
    private static volatile boolean activeCombiSds = false;
    private static volatile boolean activeCarPlayDevice = false;
    private static final ThreadLocal pttStatusSuppressDepth = new ThreadLocal();
    /** -1 = unread, 0 = US/JP stock (skip setRecognizer in external SDS), 1 = EU stock (call setRecognizer). */
    private static volatile int externalRecognizerPolicy = -1;

    private final LogChannel lc = Logger.getHMILog();
    private volatile boolean terminalModeDeviceActive = false;
    private volatile boolean terminalModeSpeechActive = false;
    private volatile boolean carPlayActive = false;
    private boolean combiSdsActive = false;
    private final Object combiSdsNotifyLock = new Object();

    public void updateActiveDeviceState(TerminalModeDevice terminalmodedevice) {
        boolean flag = terminalmodedevice.isActive();
        this.lc.log(10000000, "TerminalModeSDSHandler#updateActiveDeviceState: terminal mode device active: %1!", flag);
        synchronized (this) {
            if (!flag) {
                this.terminalModeSpeechActive = false;
            }
            boolean nextCarPlay = flag
                && terminalmodedevice.getConnectionMethod() == TerminalModeDevice.CONN_METHOD_CARPLAY;
            this.carPlayActive = nextCarPlay;
            activeCarPlayDevice = nextCarPlay;
            this.terminalModeDeviceActive = flag;
        }
        syncCombiSDSState();
    }

    public boolean isTerminalModeDeviceActive() {
        return this.terminalModeDeviceActive;
    }

    public void updateAppStates(TerminalModeAppState[] aterminalmodeappstate) {
        boolean nextSpeech = false;
        if (aterminalmodeappstate != null) {
            for (int i = 0; i < aterminalmodeappstate.length; i++) {
                TerminalModeAppState terminalmodeappstate = aterminalmodeappstate[i];
                if (terminalmodeappstate != null) {
                    this.lc.log(10000000, "TerminalModeSDSHandler#updateAppStates: %1!", terminalmodeappstate.toString());
                    if (terminalmodeappstate.getAppId() == 3 && terminalmodeappstate.isRunningOnDevice()) {
                        nextSpeech = true;
                        break;
                    }
                }
            }
        }

        if (!nextSpeech) {
            this.lc
                .log(10000000, "TerminalModeSDSHandler#updateAppStates: Currently no SDS running on terminal mode device!");
        }
        synchronized (this) {
            this.terminalModeSpeechActive = nextSpeech;
        }
        syncCombiSDSState();
    }

    private void syncCombiSDSState() {
        synchronized (this.combiSdsNotifyLock) {
            boolean wantCombi;
            boolean notify = false;
            synchronized (this) {
                wantCombi = this.carPlayActive && this.terminalModeSpeechActive;
                if (wantCombi != this.combiSdsActive) {
                    this.combiSdsActive = wantCombi;
                    notify = true;
                }
            }
            if (notify) {
                activeCombiSds = wantCombi;
                updateCombiSDSState(wantCombi);
            }
        }
    }

    public boolean isCarPlayActive() {
        return this.carPlayActive;
    }

    public static boolean isCombiSdsActive() {
        return activeCombiSds;
    }

    /** Suppress stock SDSHMIListener.checkCombiState() VC error popups (9/12/13) and its
     *  3 s tempCombiTimer when CarPlay is actively handling the steering-wheel PTT key.
     *  MMI native SDS screen buttons (pttIgnore=false), Android Auto, inactive CarPlay,
     *  and external-SDS-blocked states (pttBlocked == 5) preserve stock behavior. */
    public static boolean shouldSuppressCombiCheck(
        boolean pttIgnore,
        byte pttBlocked,
        ITerminalModeSDSHandler handler
    ) {
        if (!pttIgnore || pttBlocked == PTT_BLOCKER_EXTERNAL_SDS || handler == null) {
            return false;
        }
        if (!handler.isTerminalModeDeviceActive()) {
            return false;
        }
        if (handler instanceof TerminalModeSDSHandler) {
            return ((TerminalModeSDSHandler)handler).isCarPlayActive();
        }
        return CarPlayApp.isActive();
    }

    /** Prevent SDSHMIListener.resetTempCombiState() (tempCombiTimer expiry or disabler
     *  clear) from overwriting BAP SDS_State=14 ("External SDS") with 6 while Siri is live. */
    public static boolean shouldSuppressCombiReset() {
        return activeCombiSds;
    }

    /** Suppress VirtualGUIManager.setSDSStatusChoice() center-MMI status overlay
     *  (ChoiceModel 335: 5 = "SDS not installed", 1 = "SDS not initialized") while
     *  CarPlay is active. Stock US/EU only suppressed long-press (keyCode 23), so
     *  short-press Siri (keyCode 18) still triggered ChoiceModel 335 = 5/1; stock CN
     *  never checked TerminalMode at all. Checking CarPlayApp.isActive() in addition
     *  to activeCarPlayDevice covers units where sysConst(460)==0 prevents SDSManager
     *  from instantiating TerminalModeSDSHandler. */
    public static boolean shouldSuppressSdsStatusOverlay() {
        return activeCarPlayDevice || CarPlayApp.isActive();
    }

    /** Thread-scoped guard around SDSHMIListener.checkPTTConditions() inside
     *  SDSHMIListener.keyPressed(III)V so steering-wheel PTT keys (1400001..1400004:
     *  PTT, PTT_LONG, PTT_DOUBLE, PTT_OFF) handled while CarPlay is active do not emit
     *  center-MMI ChoiceModel 335 overlays (5 = SWaP disabled, 6 = APS/OPS, 10 = ADS,
     *  1 = waiting for language) or start statusBarTimer. Native MMI screen SDS buttons,
     *  unknown key IDs, inactive CarPlay, Android Auto, and external-SDS-blocked
     *  (pttBlocked == 5) keep stock behavior. */
    public static boolean enterPttStatusSuppress(
        int keyId,
        byte pttBlocked,
        ITerminalModeSDSHandler handler
    ) {
        if (keyId < SDS_KEY_PTT || keyId > SDS_KEY_PTT_OFF
                || !shouldSuppressCombiCheck(true, pttBlocked, handler)) {
            return false;
        }
        int[] depth = (int[])pttStatusSuppressDepth.get();
        if (depth == null) {
            pttStatusSuppressDepth.set(new int[]{ 1 });
        } else {
            depth[0]++;
        }
        return true;
    }

    public static void exitPttStatusSuppress(boolean entered) {
        if (!entered) {
            return;
        }
        int[] depth = (int[])pttStatusSuppressDepth.get();
        if (depth != null && depth[0] > 0) {
            depth[0]--;
            if (depth[0] == 0) {
                pttStatusSuppressDepth.set(null);
            }
        }
    }

    public static boolean isPttStatusSuppressed() {
        int[] depth = (int[])pttStatusSuppressDepth.get();
        return depth != null && depth[0] > 0;
    }

    /** True on EU (ER) trains where stock EU_MU1329 SDSHMIListener.updateStatusExternalSDS()
     *  also updates ChoiceModel 324 via SDSModelAccess.setRecognizer(1/0). Defaults to false
     *  so US/JP preserve stock MU1316 behavior (and manual JAR deploys fail safe to stock US). */
    public static boolean shouldUpdateExternalRecognizer() {
        int p = externalRecognizerPolicy;
        if (p < 0) {
            p = "1".equals(CarPlaySettingsUi.readEnvValue(
                CarPlaySettingsUi.ENV_FILE, "SDS_EXT_RECOGNIZER")) ? 1 : 0;
            externalRecognizerPolicy = p;
        }
        return p == 1;
    }

    public static void setExternalRecognizerForTest(boolean enabled) {
        externalRecognizerPolicy = enabled ? 1 : 0;
    }

    public static void resetExternalRecognizerForTest() {
        externalRecognizerPolicy = -1;
    }

    /** Route short PTT to Siri while CarPlay is the active terminal-mode device
     *  (SDSHMIListener.handlePTTShort only forwards to TerminalMode when this is true).
     *  BAP Combi SDS state (14/6) still tracks actual terminalModeSpeechActive only. */
    public boolean isTerminalModeSpeechActive() {
        return this.terminalModeDeviceActive && (this.terminalModeSpeechActive || this.carPlayActive);
    }

    private static void updateCombiSDSState(boolean active) {
        try {
            IFrameworkAccess fw = CarPlayApp.framework();
            BundleContext bc = fw != null ? fw.getBundleCxt() : null;
            if (bc == null) return;
            ServiceReference ref = bc.getServiceReference(CombiBAPServiceSDS.class.getName());
            if (ref == null) return;
            try {
                Object svc = bc.getService(ref);
                if (svc instanceof CombiBAPServiceSDS) {
                    int state = active ? COMBI_SDS_EXTERNAL_ACTIVE : COMBI_SDS_DEACTIVATED;
                    ((CombiBAPServiceSDS)svc).updateSDSState(state);
                    Log.i("Siri", "CombiBAPServiceSDS.updateSDSState(" + state + ")");
                }
            } finally {
                bc.ungetService(ref);
            }
        } catch (Throwable t) {
            Log.w("Siri", "CombiBAPServiceSDS update failed: " + t);
        }
    }
}
