/*
 * Replaces the stock CarPlaySpeechRequestHandler (identical on MU1316, MU1329 and MU1003):
 * with CarPlay connected, a short press of the steering-wheel voice key starts Siri.
 *
 * Stock TerminalMode (SDSAppHandler) handles the PTT key as: press -> prewarm(); long press
 * detected -> startSpeechSession() plus SPEECH owner = DEVICE (that state change is what hands
 * the microphone to the phone); long release -> SIRI STOP; short release -> abort an active
 * Siri, otherwise cancelPrewarm().  The patched TerminalModeSDSHandler routes the short press
 * here instead of to the car's own voice control.
 *
 * cancelPrewarm() (whose only caller is that short-release branch) replays the stock LONG-press
 * path on SDSAppHandler, found as the TerminalMode ISDSKeyInterceptor service:
 * pttLongDetected() enters the stock state machine (SPEECH owner = DEVICE, which routes
 * mic2_dio + ann4_dio_voice) and calls startSpeechSession().  We do NOT enqueue a second
 * CommandList via pttReleasedAfterLongPress() because PTTLongDetected appends the synchronous
 * SPEECH_INPUT DEVA audio-connection post-sequence (~500-700 ms), which would delay SIRI STOP
 * past iOS's hold-to-talk threshold and make Siri treat the short click as an empty hold-to-talk
 * release.  Instead, tapThroughStockLongPress() arms a short-lived one-shot flag so
 * startSpeechSession() emits SIRI START followed immediately by SIRI STOP (a true CarPlay button
 * tap, <1 ms apart) while stock changeState(SPEECH = DEVICE) routes the mic and speaker.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package de.audi.app.terminalmode.smartphone.carplay;

import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.framework.Log;
import de.audi.app.terminalmode.IContext;
import de.audi.app.terminalmode.dsi.carplay.ICarplayDSIController;
import de.audi.app.terminalmode.dsi.carplay.SiriAction;
import de.audi.app.terminalmode.osgi.IServiceManager;
import de.audi.app.terminalmode.smartphone.ISpeechRequestHandler;
import de.audi.atip.interapp.ISDSKeyInterceptor;
import org.osgi.framework.ServiceReference;

public class CarPlaySpeechRequestHandler implements ISpeechRequestHandler {
    private static final String TM_SDS_HANDLER = "de.audi.app.terminalmode.SDSAppHandler";
    private static final long TAP_STOP_ARM_WINDOW_MS = 500L;
    private final IContext context;
    private final ICarplayDSIController dioDSIController;
    private long tapStopArmedAtMs = 0L;

    public CarPlaySpeechRequestHandler(IContext icontext, ICarplayDSIController icarplaydsicontroller) {
        this.context = icontext;
        this.dioDSIController = icarplaydsicontroller;
    }

    public void prewarm() {
        disarmTapStop();
        this.dioDSIController.requestSIRIAction(SiriAction.SIRIACTION_PREWARM);
    }

    /** Short-release fallback: start Siri via stock long-press path. */
    public void cancelPrewarm() {
        if (tapThroughStockLongPress()) return;
        disarmTapStop();
        this.dioDSIController.requestSIRIAction(SiriAction.SIRIACTION_START);
        this.dioDSIController.requestSIRIAction(SiriAction.SIRIACTION_STOP);
    }

    private boolean tapThroughStockLongPress() {
        if (!CarPlayApp.isActive()) return false;
        try {
            IServiceManager sm = this.context != null ? this.context.getServiceManager() : null;
            ServiceReference[] refs = sm != null ? sm.getServiceReferences(ISDSKeyInterceptor.class) : null;
            for (int i = 0; refs != null && i < refs.length; i++) {
                Object s = sm.getService(refs[i]);
                if (s == null) continue;
                try {
                    if (s instanceof ISDSKeyInterceptor && TM_SDS_HANDLER.equals(s.getClass().getName())) {
                        ISDSKeyInterceptor tm = (ISDSKeyInterceptor)s;
                        Log.i("Siri", "voice key short press -> Siri tap (stock long-press path)");
                        armTapStop();
                        tm.pttLongDetected();
                        return true;
                    }
                } finally {
                    sm.releaseService(refs[i]);
                }
            }
        } catch (Throwable t) {
            disarmTapStop();
            Log.w("Siri", "voice key short press: stock long-press path failed: " + t);
        }
        return false;
    }

    public void startSpeechSession() {
        boolean sendImmediateStop = consumeTapStop();
        this.dioDSIController.requestSIRIAction(SiriAction.SIRIACTION_START);
        if (sendImmediateStop) {
            this.dioDSIController.requestSIRIAction(SiriAction.SIRIACTION_STOP);
        }
    }

    public void abortActiveSpeechSession() {
        disarmTapStop();
        this.dioDSIController.requestSIRIAction(SiriAction.SIRIACTION_START);
        this.dioDSIController.requestSIRIAction(SiriAction.SIRIACTION_STOP);
    }

    public void pttReleasedAfterLongPress() {
        disarmTapStop();
        this.dioDSIController.requestSIRIAction(SiriAction.SIRIACTION_STOP);
    }

    private synchronized void armTapStop() {
        long now = System.currentTimeMillis();
        this.tapStopArmedAtMs = now != 0L ? now : 1L;
    }

    private synchronized void disarmTapStop() {
        this.tapStopArmedAtMs = 0L;
    }

    private synchronized boolean consumeTapStop() {
        long armed = this.tapStopArmedAtMs;
        this.tapStopArmedAtMs = 0L;
        if (armed == 0L) return false;
        long elapsed = System.currentTimeMillis() - armed;
        return elapsed >= 0L && elapsed <= TAP_STOP_ARM_WINDOW_MS;
    }
}
