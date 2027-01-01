package de.audi.app.terminalmode.dsi.carplay;

import com.luka.carplay.telephony.CarPlayDisclaimerSkip;
import com.luka.carplay.telephony.GatedPhoneService;
import de.audi.app.terminalmode.IContext;
import de.audi.app.terminalmode.ITerminalModeConfiguration;
import de.audi.app.terminalmode.SmartphoneManager;
import de.audi.app.terminalmode.TerminalModeUtils;
import de.audi.app.terminalmode.diagnosis.IDiagnosisCommandProvider;
import de.audi.app.terminalmode.dsi.AbstractDSIController;
import de.audi.app.terminalmode.dsi.AbstractDispatcherRunnable;
import de.audi.app.terminalmode.dsi.IAppState;
import de.audi.app.terminalmode.dsi.IDSIAppState;
import de.audi.app.terminalmode.dsi.IDSIResource;
import de.audi.app.terminalmode.dsi.IResource;
import de.audi.app.terminalmode.events.CallStateChangedEvent;
import de.audi.app.terminalmode.events.DefaultEventListener;
import de.audi.app.terminalmode.events.IEventBus;
import de.audi.app.terminalmode.events.PhoneStateChangedEvent;
import de.audi.app.terminalmode.events.PlayPositionEvent;
import de.audi.app.terminalmode.events.PlayPositionLogEvent;
import de.audi.app.terminalmode.events.PlayPositionLogger;
import de.audi.app.terminalmode.events.PlayPositionLoggerConfiguration;
import de.audi.app.terminalmode.events.PlaybackInfoChangedEvent;
import de.audi.app.terminalmode.events.TrackDataChangedEvent;
import de.audi.app.terminalmode.events.TrackPlayPositionEvent;
import de.audi.app.terminalmode.keyevents.ITerminalModeDSIKeyEventsController;
import de.audi.app.terminalmode.keyevents.Key;
import de.audi.app.terminalmode.keyevents.KeyState;
import de.audi.app.terminalmode.logging.Arrays2;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.log.LogChannel;
import de.audi.atip.utils.generics.GList;
import de.audi.atip.utils.generics.Generics;
import de.esolutions.fw.util.commons.Buffer;
import de.esolutions.fw.util.commons.job.DispatcherBase;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import org.dsi.ifc.base.DSIBase;
import org.dsi.ifc.base.DSIListener;
import org.dsi.ifc.carplay.AppState;
import org.dsi.ifc.carplay.AppStateRequest;
import org.dsi.ifc.carplay.CallState;
import org.dsi.ifc.carplay.DSICarplay;
import org.dsi.ifc.carplay.DSICarplayListener;
import org.dsi.ifc.carplay.DeviceInfo;
import org.dsi.ifc.carplay.PlaybackInfo;
import org.dsi.ifc.carplay.Resource;
import org.dsi.ifc.carplay.ResourceRequest;
import org.dsi.ifc.carplay.ServiceConfiguration;
import org.dsi.ifc.carplay.TelephonyState;
import org.dsi.ifc.carplay.TouchEvent;
import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.core.CarPlayAudioFocusPolicy;
import com.luka.carplay.core.CarPlayAutoPlay;
import com.luka.carplay.core.TransportDevicePolicy;
import com.luka.carplay.core.CarPlayMusicApp;
import com.luka.carplay.core.CarPlayMusicReturn;
import com.luka.carplay.core.CarPlayStartModeGate;
import com.luka.carplay.core.CarPlayStartScreen;
import com.luka.carplay.core.CarPlayWakeResume;
import com.luka.carplay.framework.Log;
import com.luka.carplay.input.CursorPad;
import com.luka.carplay.input.TouchpadController;
import com.luka.carplay.input.ConsoleKeyCarPlay;
import com.luka.carplay.connectivity.CarPlayBtProfileGuard;
import com.luka.carplay.connectivity.CarPlaySettingsUi;
import com.luka.carplay.input.SeekHold;
import com.luka.carplay.core.SteeringWheelInputModule;
import de.audi.app.terminalmode.device.IActiveDeviceStateListener;
import de.audi.app.terminalmode.device.IDeviceManager;
import de.audi.app.terminalmode.device.TMDevice;
import de.audi.app.terminalmode.statemachine.ITMStateListener;
import de.audi.app.terminalmode.device.TMDeviceID;
import de.audi.app.terminalmode.statemachine.IStateHandler;
import de.audi.app.terminalmode.statemachine.TMState;
import de.audi.atip.utils.generics.Consumer;
import de.audi.atip.utils.reactive.observables.Subscription;
import de.audi.atip.utils.reactive.properties.ReadOnlyProperty;
import org.dsi.ifc.carplay.TrackData;
import org.dsi.ifc.global.ResourceLocator;

public class CarplayDSILifecycleController extends AbstractDSIController implements IDiagnosisCommandProvider {
    private final DSICarplaySafeProxy dsiCarplayProxy;
    private final DSICarplaySafe dsiCarplaySafe;
    private final ITerminalModeConfiguration configuration;
    private final CarplayDSILifecycleController.DSICarplayListenerImpl dsiCarPlayListener;
    private volatile Key lastJoystickkey;
    private final CarplayDSILifecycleController.CarplayDSIController carPlayDsiController;
    private final ITerminalModeDSIKeyEventsController keyEventController;
    private final IFrameworkAccess fw;
    private final IContext tmManager;
    private final IDSICarplayTransferObjectFactory transferObjectFactory;
    private volatile TouchEvent[] lastFingers;
    private final SeekHold seekHold = new SeekHold();
    private final CarPlayMusicApp musicApp = new CarPlayMusicApp();
    private static final String postButton = "postButton(CarplayId)";
    private static final String requestUI = "requestUI";

    public CarplayDSILifecycleController(
        IContext icontext,
        IDSICarplayTransferObjectFactory idsicarplaytransferobjectfactory,
        DSICarplaySafe dsicarplaysafe,
        CarplayDSILifecycleController.DSICarplayListenerImpl carplaydsilifecyclecontroller$dsicarplaylistenerimpl,
        DSICarplaySafeProxy dsicarplaysafeproxy
    ) {
        super(
            0,
            icontext.getServiceManager(),
            icontext.getFramework(),
            icontext.getDispatcher(),
            true,
            icontext.getLogger().dsi()
        );
        this.dsiCarplaySafe = dsicarplaysafe;
        this.dsiCarplayProxy = dsicarplaysafeproxy;
        this.dsiCarPlayListener = carplaydsilifecyclecontroller$dsicarplaylistenerimpl;
        this.dsiCarPlayListener.setDsiCarplaySafe(dsicarplaysafe);
        this.carPlayDsiController = new CarplayDSILifecycleController.CarplayDSIController(this);
        final CarplayDSILifecycleController.CarplayDSIController startScreenController = this.carPlayDsiController;
        this.dsiCarPlayListener.setStartScreenCheck(new Runnable() {
            public void run() {
                startScreenController.requestStartScreenIfDue();
            }
        });
        this.configuration = icontext.getConfiguration();
        this.keyEventController = new CarplayDSILifecycleController.TerminalModeDSIKeyEventsController(this);
        this.fw = icontext.getFramework();
        this.tmManager = icontext;
        icontext.getDiagnosisManager().addCommandProvider(0, this);
        this.transferObjectFactory = idsicarplaytransferobjectfactory;
        this.dsiCarPlayListener.seekHold = this.seekHold;
        final DSICarplaySafe seekKeys = dsicarplaysafe;
        this.musicApp.start();
        this.seekHold.start(new SeekHold.Keys() {
            public void press(int button) {
                seekKeys.postButtonEvent(button, 0);
                seekKeys.postButtonEvent(button, 1);
            }
        });
    }

    public void init() {
        super.init();
        this.startDSI();
        this.dsiCarPlayListener.init();
        this.carPlayDsiController.init();
        /* The same component object can be deinit/init'd; deinit clears the singleton sink. */
        ((CarplayDSILifecycleController.TerminalModeDSIKeyEventsController)this.keyEventController)
            .installTouchpadSink();
        /* Cluster telephone tab actions -> CarPlay (GatedPhoneListener).
         * When CarPlay is in the background on the MMI (RESOURCE_MAIN_SCREEN not owned
         * by DEVICE), requestUI2("tel:...") alone is ignored by iOS and overwritten by
         * CarPlayDSIManager$RequestModeChangeCarPlay's requestUI(0) when the MMI later
         * switches to CarPlay.  Record the pending tel: URL and trigger the MMI mode
         * switch to CarPlay so the call starts and brings CarPlay to the foreground. */
        final DSICarplaySafe dsi = this.dsiCarplaySafe;
        final IFrameworkAccess fwAccess = this.fw;
        final CarplayDSILifecycleController.DSICarplayListenerImpl listener = this.dsiCarPlayListener;
        final CarplayDSILifecycleController.CarplayDSIController controller = this.carPlayDsiController;
        GatedPhoneService.setCommands(new GatedPhoneService.Commands() {
            public void dial(String number) {
                String clean = GatedPhoneService.sanitizeDialNumber(number);
                String target = clean.length() > 0 ? clean : number;
                String url = "tel:" + target;
                controller.cancelPendingUi();
                if (!listener.isScreenOwnedByDevice()) {
                    listener.setPendingTelUrl(url);
                    CarPlayDisclaimerSkip.press(fwAccess, "VC dial");
                }
                dsi.requestUI2(url);
            }
        });
    }

    private static volatile boolean appStatePhoneOrSpeech;
    private static volatile boolean mainAudioPhoneOrSpeech;
    /** The part of the two above that is a call or a ringtone, not speech. */
    private static volatile boolean appStatePhone, mainAudioPhone;
    private static volatile long lastPhoneOrSpeechAudioMs;

    static void noteAppStatePhoneOrSpeech(boolean active) {
        if (active) {
            appStatePhoneOrSpeech = true;
            lastPhoneOrSpeechAudioMs = System.currentTimeMillis();
        } else if (appStatePhoneOrSpeech) {
            appStatePhoneOrSpeech = false;
            lastPhoneOrSpeechAudioMs = System.currentTimeMillis();
        }
    }

    static void noteMainAudioPhoneOrSpeech(boolean active) {
        if (active) {
            mainAudioPhoneOrSpeech = true;
            lastPhoneOrSpeechAudioMs = System.currentTimeMillis();
        } else if (mainAudioPhoneOrSpeech) {
            mainAudioPhoneOrSpeech = false;
            lastPhoneOrSpeechAudioMs = System.currentTimeMillis();
        }
    }

    static void noteCallStateChanged() {
        lastPhoneOrSpeechAudioMs = System.currentTimeMillis();
    }

    public static long getAudioFocusReleaseDelayMs() {
        if (!com.luka.carplay.core.CarPlayApp.isActive()) return 0L;
        if (appStatePhoneOrSpeech || mainAudioPhoneOrSpeech || GatedPhoneService.hasActiveCalls()) {
            return 1000L;
        }
        long last = lastPhoneOrSpeechAudioMs;
        if (last == 0L) return 0L;
        long elapsed = System.currentTimeMillis() - last;
        if (elapsed < 0L || elapsed >= 3000L) return 0L;
        return 3000L - elapsed + 50L;
    }

    public static boolean shouldKeepAudioFocusOnRelease() {
        return getAudioFocusReleaseDelayMs() > 0L;
    }

    public void deinit() {
        /* Invalidate pending startup mode/UI state before super.deinit() closes the DSI tracker. */
        this.carPlayDsiController.resetGate("deinit");
        /* Remove the touch sink installed at CarPlay start — the TouchpadController is a
         * long-lived singleton, so leaving it set would let post-session touchpad gestures
         * inject into the torn-down DSI proxy (stale-DSI injection) and accumulate across
         * connect cycles. */
        CursorPad.ending(this.dsiCarplaySafe);
        TouchpadController.getInstance().setTouchSink(null);
        try { ConsoleKeyCarPlay.uninstall(this.fw); } catch (Throwable t) { }
        ConsoleKeyCarPlay.setUiRequester(null);
        ConsoleKeyCarPlay.setUrlRequester(null);
        ConsoleKeyCarPlay.setScreenChecker(null);
        ConsoleKeyCarPlay.setScreenResetter(null);
        ConsoleKeyCarPlay.setMusicReturner(null);
        CarPlayWakeResume.setListener(null);
        GatedPhoneService.setCommands(null);
        this.dsiCarPlayListener.resetPlaybackState();
        super.deinit();
        this.carPlayDsiController.deinit();
    }

    public ICarplayDSIController getDioDsiController() {
        return this.carPlayDsiController;
    }

    public ITerminalModeDSIKeyEventsController getKeyEventController() {
        return this.keyEventController;
    }

    protected Class getDSIServiceClass() {
        return org.dsi.ifc.carplay.DSICarplay.class;
    }

    protected DSIListener getDSIListener() {
        return this.dsiCarPlayListener;
    }

    protected Class getDSIListenerClass() {
        return org.dsi.ifc.carplay.DSICarplayListener.class;
    }

    protected void addDSIService(final DSIBase dsibase) {
        this.carPlayDsiController.executeBind(true, "addDSIService", new Runnable() {
            public void run() {
                CarplayDSILifecycleController.this.dsiCarplayProxy.addDSIService((DSICarplay)dsibase);
            }
        });
    }

    protected void removeDSIService() {
        this.carPlayDsiController.executeBind(false, "removeDSIService", new Runnable() {
            public void run() {
                try {
                    CursorPad.stop(CarplayDSILifecycleController.this.dsiCarplaySafe);
                    CarplayDSILifecycleController.this.dsiCarPlayListener.resetScreenOwnership();
                    com.luka.carplay.rgd.NativeRouteStop.onNavigationOwner(0);
                } finally {
                    CarplayDSILifecycleController.this.dsiCarplayProxy.removeDSIService();
                }
            }
        });
    }

    public String[] getDiagKeys() {
        return new String[]{postButton, requestUI};
    }

    public void executeDiagCommand(String s, String[] astring) {
        if (postButton.equals(s) && astring.length > 0) {
            int i = Integer.parseInt(astring[0]);
            this.dsiCarplaySafe.postButtonEvent(i, 0);
            this.dsiCarplaySafe.postButtonEvent(i, 1);
        } else if (requestUI.equals(s)) {
            this.dsiCarplaySafe.requestUI(0);
        }
    }

    private class CarplayDSIController extends DefaultEventListener implements ICarplayDSIController {
        private static final String DSI_TEL_IDENTIFIER = "tel:";
        private static final String LOGCLASS = "CarplayDSIController";
        private final CarplayDSILifecycleController this$0;
        private final CarPlayStartModeGate startModeGate;
        private final ThreadLocal pairedConstraintUiToken = new ThreadLocal();
        private final Object observerLock = new Object();
        private volatile IStateHandler stateHandler;
        private boolean missingStateHandlerLogged;
        private Subscription serviceStartedSub;
        private IStateHandler observedStateHandler;
        private ITMStateListener stateListener;
        private IDeviceManager observedDeviceManager;
        private IActiveDeviceStateListener activeDeviceListener;

        private CarplayDSIController(CarplayDSILifecycleController carplaydsilifecyclecontroller) {
            this.this$0 = carplaydsilifecyclecontroller;
            this.startModeGate = new CarPlayStartModeGate(new CarPlayStartModeGate.Sink() {
                public void sendModeChange(CarPlayStartModeGate.ModeBatch batch, boolean deferred) {
                    CarplayDSIController.this.sendModeBatchNow(batch, deferred);
                }

                public void sendUiZero(long capturedUrlSeq) {
                    CarplayDSIController.this.sendUiZeroNow(capturedUrlSeq);
                }

                public CarPlayStartModeGate.LiveState probeLiveState() {
                    return CarplayDSIController.this.readLiveState();
                }

                public boolean isActivationStillValid(Object startDeviceKey, Object eventDeviceKey) {
                    return CarplayDSIController.this.checkActivationStillValid(startDeviceKey, eventDeviceKey);
                }

                public void scheduleRebindCheck(final long generation, final long bindingEpoch) {
                    DispatcherBase disp = CarplayDSIController.this.getDispatcherSafe();
                    if (disp != null) {
                        disp.execute(new AbstractDispatcherRunnable("carplayModeGate.rebindCheck") {
                            public void run() {
                                CarplayDSIController.this.runRebindCheck(generation, bindingEpoch);
                            }
                        });
                    } else {
                        Log.w("ModeGate", "TM dispatcher unavailable during rebind check; evaluating inline");
                        CarplayDSIController.this.runRebindCheck(generation, bindingEpoch);
                    }
                }
            });
        }

        public void responseUpdateMainAudioType(int i) {
            this.this$0.logger.log(1000000, "[%1.responseUpdateMainAudioType]", LOGCLASS);
            this.this$0.dsiCarplaySafe.responseUpdateMainAudioType(i);
            if (i > 0 && i <= 255) {
                CarplayBus.getInstance().sendBinary(
                    CarplayBus.CMD_AUDIO_TYPE_ACK,
                    new byte[] { (byte)i }
                );
            }
        }

        public void deinit() {
            this.unregisterModeGateObservers();
            this.resetGate("controller-deinit");
            com.luka.carplay.rgd.NativeRouteStop.onNavigationOwner(0);
            this.this$0.tmManager.getEventBus().unregisterListener(this);
        }

        public void init() {
            this.this$0.tmManager.getEventBus().registerListener(this);
            this.registerModeGateObservers();
        }

        public void deviceActivated(TMDevice tmDevice) {
            if (tmDevice == null || !tmDevice.isCarplayDevice()) {
                CarPlayStartModeGate.SessionToken tok = this.startModeGate.getActiveSessionToken();
                if (tok != null) {
                    /* Validate non-CarPlay bus callback against current selection before resetting. */
                    IDeviceManager dm = this.getDeviceManagerSafe();
                    if (dm != null) {
                        try {
                            TMDevice cur = dm.getActiveDevice();
                            if (cur != null && cur.isValid() && cur.isCarplayDevice() && cur.isSelected()
                                && (tok.deviceKey == null || tok.deviceKey.equals(cur.getUniqueID()))) {
                                return;
                            }
                        } catch (Throwable t) {
                        }
                    }
                    this.pairedConstraintUiToken.set(null);
                    this.startModeGate.resetIfToken(tok.generation, tok.bindingEpoch, "non-carplay-activated");
                }
                return;
            }
            this.startModeGate.onDeviceActivated(tmDevice.getUniqueID());
            this.requestStartScreenIfDue();
        }

        /** Requests the chosen start screen once per session; see CarPlayStartScreen. */
        void requestStartScreenIfDue() {
            try {
                DSICarplayListenerImpl listener = this.this$0.dsiCarPlayListener;
                if (!listener.startScreen.take(
                        this.startModeGate.getState() == CarPlayStartModeGate.STATE_ACTIVE,
                        listener.isScreenOwnedByDevice(),
                        appStatePhoneOrSpeech || mainAudioPhoneOrSpeech || GatedPhoneService.hasActiveCalls())) {
                    return;
                }
                String url = ConsoleKeyCarPlay.urlFor(CarPlaySettingsUi.getStartScreenAction());
                if (url == null) return;
                Log.w("StartScreen", "requesting " + url);
                if (ConsoleKeyCarPlay.URL_HOME.equals(url)) {
                    this.this$0.dsiCarplaySafe.postButtonEvent(2, 0);
                    this.this$0.dsiCarplaySafe.postButtonEvent(2, 1);
                } else {
                    this.this$0.dsiCarplaySafe.requestUI2(url);
                }
            } catch (Throwable t) {
                Log.w("StartScreen", "request failed", t);
            }
        }

        /** This session started with main audio borrowed, not given back yet. */
        private volatile boolean startLoan;

        /** Follows a new session with the Auto-Play Music option on; see CarPlayAutoPlay. */
        void startAutoPlay() {
            CarPlayAutoPlay autoPlay = this.this$0.dsiCarPlayListener.autoPlay;
            if (!CarPlaySettingsUi.isAutoPlayEnabled()) {
                Log.w("AutoPlay", "off: switched off in the settings");
                return;
            }
            int gen = autoPlay.arm(System.currentTimeMillis());
            Log.w("AutoPlay", "armed, focusHeld=" + CarPlayAudioFocusPolicy.isHoldingFocusForPhone());
            /* The iPhone may have reported its state while startService was still returning. */
            PlaybackInfoChangedEvent.PlaybackState state = this.this$0.dsiCarPlayListener.notifiedPlaybackState;
            if (state != null) this.this$0.dsiCarPlayListener.feedAutoPlay(state);
            this.scheduleAutoPlay(gen);
        }

        private void scheduleAutoPlay(final int gen) {
            DispatcherBase d = this.getDispatcherSafe();
            if (d == null) return;
            try {
                d.execute(new AbstractDispatcherRunnable("CarPlayAutoPlay.poll") {
                    public void run() {
                        CarplayDSIController.this.pollAutoPlay(gen);
                    }
                }, CarPlayAutoPlay.POLL_MS);
            } catch (Throwable t) {
                Log.w("AutoPlay", "schedule failed", t);
            }
        }

        /** Starts music, and only music: Play would start whatever the iPhone played last. */
        private void startMusic(int attempt) {
            int what = this.this$0.musicApp.choose(attempt);
            if (what == CarPlayMusicApp.PLAY) {
                /* The discrete Play button stock resume() sends, never the Play/Pause toggle. */
                this.this$0.dsiCarplaySafe.postButtonEvent(this.mapButtonId(6), 0);
                this.this$0.dsiCarplaySafe.postButtonEvent(this.mapButtonId(6), 1);
            } else if (what == CarPlayMusicApp.MUSIC_APP) {
                CarplayBus.getInstance().sendBinary(CarplayBus.CMD_MUSIC_START, new byte[0]);
            }
        }

        private void pollAutoPlay(int gen) {
            try {
                CarPlayStartModeGate.LiveState live = this.readLiveState();
                boolean call = appStatePhone || mainAudioPhone || GatedPhoneService.hasActiveCalls();
                boolean message = this.this$0.dsiCarPlayListener.autoPlay.messageSpeaks(
                    this.this$0.musicApp.isMessage());
                boolean blocked = !live.seeded || live.audioRestricted || live.audioPausedOrMuted || call
                    || ((appStatePhoneOrSpeech || mainAudioPhoneOrSpeech) && !message);
                /* A hold near a track's end goes on after the release: a Play before its jump undoes it. */
                this.this$0.dsiCarPlayListener.autoPlay.onSeek(
                    this.this$0.seekHold.isBusy(), System.currentTimeMillis());
                boolean active = this.startModeGate.getState() == CarPlayStartModeGate.STATE_ACTIVE;
                if (active && this.this$0.dsiCarPlayListener.autoPlay.stopMessage(
                        call, System.currentTimeMillis())) {
                    this.this$0.dsiCarplaySafe.postButtonEvent(this.mapButtonId(7), 0);
                    this.this$0.dsiCarplaySafe.postButtonEvent(this.mapButtonId(7), 1);
                }
                boolean bluetooth = this.this$0.dsiCarPlayListener.autoPlay.waitForBluetooth(
                    CarPlayBtProfileGuard.areServicesLeaving(), this.isWirelessDevice(), active, System.currentTimeMillis());
                int what = this.this$0.dsiCarPlayListener.autoPlay.poll(gen, System.currentTimeMillis(),
                    active, blocked);
                if (what == CarPlayAutoPlay.DONE) return;
                if (active && !blocked && !bluetooth && this.this$0.dsiCarPlayListener.musicReturn.hasOwner()) this.endStartLoan();
                if (what == CarPlayAutoPlay.PLAY) {
                    this.startMusic(this.this$0.dsiCarPlayListener.autoPlay.attempt());
                } else if (what == CarPlayAutoPlay.RECLAIM) {
                    this.returnMusic();
                }
            } catch (Throwable t) {
                Log.w("AutoPlay", "poll failed", t);
                return;
            }
            this.scheduleAutoPlay(gen);
        }

        private static final String AUDIO_OFFER = "console key opened the player";
        private static final String AUDIO_RELEASE = "console key opened the player, end of borrow";
        private static final String AUDIO_UNTAKE = "console key opened the player, no answer to Play";

        /** A console key opened the CarPlay player; see CarPlayMusicReturn. */
        void returnMusic() {
            int gen = this.this$0.dsiCarPlayListener.musicReturn.start(System.currentTimeMillis(),
                CarPlayAudioFocusPolicy.carAudioApp() >= 0, CarPlaySettingsUi.isAutoPlayEnabled());
            if (gen != 0) this.scheduleMusicReturn(gen);
        }

        /** The MMI was switched off or on; see CarPlayWakeResume. */
        void onStandby(boolean standby) {
            CarPlayWakeResume wake = this.this$0.dsiCarPlayListener.wakeResume;
            if (standby) {
                wake.onStandby(this.startModeGate.getState() == CarPlayStartModeGate.STATE_ACTIVE);
                return;
            }
            int gen = wake.onWake(System.currentTimeMillis());
            if (gen != 0) this.scheduleWakeResume(gen);
        }

        private void scheduleWakeResume(final int gen) {
            DispatcherBase d = this.getDispatcherSafe();
            if (d == null) return;
            try {
                d.execute(new AbstractDispatcherRunnable("CarPlayWakeResume.poll") {
                    public void run() {
                        CarplayDSIController.this.pollWakeResume(gen);
                    }
                }, CarPlayWakeResume.POLL_MS);
            } catch (Throwable t) {
                Log.w("WakeResume", "schedule failed", t);
            }
        }

        private void pollWakeResume(int gen) {
            try {
                if (!CarPlaySettingsUi.isAutoPlayEnabled()) return;
                int what = this.this$0.dsiCarPlayListener.wakeResume.poll(gen, System.currentTimeMillis(),
                    this.startModeGate.getState() == CarPlayStartModeGate.STATE_ACTIVE,
                    appStatePhoneOrSpeech || mainAudioPhoneOrSpeech || GatedPhoneService.hasActiveCalls(),
                    CarPlayAudioFocusPolicy.carAudioApp() >= 0);
                if (what == CarPlayWakeResume.DONE) return;
                if (what == CarPlayWakeResume.OPEN) {
                    if (!ConsoleKeyCarPlay.openAfterWake(CarPlaySettingsUi.getStartScreenAction())) {
                        Log.w("WakeResume", "CarPlay could not be opened");
                    }
                } else if (what == CarPlayWakeResume.RETURN) {
                    this.returnMusic();
                    return;
                } else if (what == CarPlayWakeResume.PLAY) {
                    this.startAutoPlay();
                    this.this$0.dsiCarPlayListener.autoPlay.onAudioOwner(true, System.currentTimeMillis());
                    return;
                }
            } catch (Throwable t) {
                Log.w("WakeResume", "poll failed", t);
                return;
            }
            this.scheduleWakeResume(gen);
        }

        private void scheduleMusicReturn(final int gen) {
            DispatcherBase d = this.getDispatcherSafe();
            if (d == null) return;
            try {
                d.execute(new AbstractDispatcherRunnable("CarPlayMusicReturn.poll") {
                    public void run() {
                        CarplayDSIController.this.pollMusicReturn(gen);
                    }
                }, CarPlayMusicReturn.POLL_MS);
            } catch (Throwable t) {
                Log.w("MusicReturn", "schedule failed", t);
            }
        }

        private void pollMusicReturn(int gen) {
            try {
                CarPlayStartModeGate.LiveState live = this.readLiveState();
                boolean blocked = !live.seeded || live.audioRestricted || live.audioPausedOrMuted
                    || appStatePhoneOrSpeech || mainAudioPhoneOrSpeech || GatedPhoneService.hasActiveCalls()
                    || this.startModeGate.getState() != CarPlayStartModeGate.STATE_ACTIVE;
                int what = this.this$0.dsiCarPlayListener.musicReturn.poll(gen, System.currentTimeMillis(), blocked);
                if (what == CarPlayMusicReturn.DONE) return;
                if (what == CarPlayMusicReturn.RELEASE) {
                    this.requestModeChange(new IDSIAppState[0],
                        new IDSIResource[]{new CarPlayResource(3, 2, 0)}, AUDIO_RELEASE);
                } else if (what == CarPlayMusicReturn.OFFER || what == CarPlayMusicReturn.UNTAKE) {
                    /* Media audio (3); requestModeChange() puts in the transfer and its terms.
                     * Only the phone is told; TMState follows its report, and that edge requests
                     * the audio focus as usual. */
                    boolean offer = what == CarPlayMusicReturn.OFFER;
                    this.requestModeChange(new IDSIAppState[0],
                        new IDSIResource[]{new CarPlayResource(3, offer ? 1 : 2, 0)},
                        offer ? AUDIO_OFFER : AUDIO_UNTAKE);
                } else if (what == CarPlayMusicReturn.PLAY) {
                    this.startMusic(this.this$0.dsiCarPlayListener.musicReturn.attempt());
                }
            } catch (Throwable t) {
                Log.w("MusicReturn", "poll failed", t);
                return;
            }
            this.scheduleMusicReturn(gen);
        }

        void executeBind(boolean isAdd, String reason, Runnable physicalAction) {
            this.pairedConstraintUiToken.set(null);
            this.startModeGate.executeBind(isAdd, reason, physicalAction);
        }

        void releaseWriter(CarPlayStartModeGate.WriterPermit permit) {
            this.startModeGate.releaseWriter(permit);
        }

        void resetGate(String reason) {
            this.pairedConstraintUiToken.set(null);
            this.startModeGate.reset(reason);
        }

        void cancelPendingUi() {
            /* Every explicit target (console key, preset, dial) comes through here. */
            this.this$0.dsiCarPlayListener.startScreen.cancel("another screen was opened");
            this.this$0.dsiCarPlayListener.autoPlay.onScreenOpened(System.currentTimeMillis());
            this.pairedConstraintUiToken.set(null);
            this.startModeGate.cancelPendingUi();
        }

        void submitExplicitUiZero() {
            this.pairedConstraintUiToken.set(null);
            long capturedUrlSeq = this.this$0.dsiCarPlayListener.getActivePendingTelUrlSeq(System.currentTimeMillis());
            this.startModeGate.submitUiZero(false, -1L, -1L, 0L, capturedUrlSeq, -1L);
        }

        private IStateHandler resolveStateHandler() {
            IStateHandler sh = this.stateHandler;
            if (sh != null) return sh;
            if (this.this$0.tmManager == null) return null;
            try {
                sh = (IStateHandler)this.this$0.tmManager.get(IStateHandler.class);
            } catch (Throwable t) {
                sh = null;
            }
            if (sh != null) {
                this.stateHandler = sh;
            } else if (!this.missingStateHandlerLogged) {
                this.missingStateHandlerLogged = true;
                Log.w("ModeGate", "IStateHandler binding unavailable; gating uses deviceActivated fallback");
            }
            return sh;
        }

        private IDeviceManager getDeviceManagerSafe() {
            if (this.this$0.tmManager == null) return null;
            try {
                return this.this$0.tmManager.getDeviceManager();
            } catch (Throwable t) {
                return null;
            }
        }

        private DispatcherBase getDispatcherSafe() {
            if (this.this$0.tmManager == null) return null;
            try {
                return this.this$0.tmManager.getDispatcher();
            } catch (Throwable t) {
                return null;
            }
        }

        private void registerModeGateObservers() {
            synchronized (this.observerLock) {
                this.unregisterModeGateObserversLocked();
                IStateHandler sh = this.resolveStateHandler();
                if (sh != null) {
                    try {
                        ReadOnlyProperty prop = sh.getServiceStartedProperty();
                        if (prop != null) {
                            /* NotifyOnAddProperty.observeNonSticky() delivers false->false
                             * (e.g. StopService after activation timeout) and skips initial replay. */
                            this.serviceStartedSub = prop.observeNonSticky().subscribe(new Consumer() {
                                public void accept(Object value) {
                                    if (Boolean.FALSE.equals(value)) {
                                        CarplayDSIController.this.pairedConstraintUiToken.set(null);
                                        CarplayDSIController.this.startModeGate.reset("serviceStarted=false");
                                    } else if (Boolean.TRUE.equals(value)) {
                                        CarplayDSIController.this.startModeGate.notifyActivationSignal();
                                        if (CarplayDSIController.this.startModeGate.hadRejectedActivation()) {
                                            CarplayDSIController.this.retryRejectedActivationFromCurrentDevice();
                                        }
                                    }
                                }
                            });
                        }
                    } catch (Throwable t) {
                        Log.w("ModeGate", "failed to subscribe serviceStartedProperty", t);
                    }
                    ITMStateListener sl = new ITMStateListener() {
                        public void updateState(TMState tmState) {
                            CarplayDSIController.this.startModeGate.onLiveStateUpdated();
                            CarplayDSIController.this.requestStartScreenIfDue();
                        }
                    };
                    try {
                        this.observedStateHandler = sh;
                        this.stateListener = sl;
                        sh.addStateListener(sl);
                    } catch (Throwable t) {
                        this.observedStateHandler = null;
                        this.stateListener = null;
                        Log.w("ModeGate", "failed to register stateListener", t);
                    }
                }
                IDeviceManager dm = this.getDeviceManagerSafe();
                if (dm != null) {
                    IActiveDeviceStateListener devListener = new IActiveDeviceStateListener() {
                        public void updateActiveDeviceState(TMDevice dev) {
                            CarplayDSIController.this.handleActiveDeviceState(dev);
                        }
                    };
                    try {
                        this.observedDeviceManager = dm;
                        this.activeDeviceListener = devListener;
                        dm.addActiveDeviceListener(devListener);
                    } catch (Throwable t) {
                        this.observedDeviceManager = null;
                        this.activeDeviceListener = null;
                        Log.w("ModeGate", "failed to register activeDeviceListener", t);
                    }
                }
            }
        }

        private void unregisterModeGateObservers() {
            synchronized (this.observerLock) {
                this.unregisterModeGateObserversLocked();
            }
        }

        private void unregisterModeGateObserversLocked() {
            if (this.serviceStartedSub != null) {
                try {
                    this.serviceStartedSub.cancel();
                } catch (Throwable t) {
                }
                this.serviceStartedSub = null;
            }
            if (this.observedStateHandler != null && this.stateListener != null) {
                try {
                    this.observedStateHandler.removeStateListener(this.stateListener);
                } catch (Throwable t) {
                }
            }
            this.observedStateHandler = null;
            this.stateListener = null;
            if (this.observedDeviceManager != null && this.activeDeviceListener != null) {
                try {
                    this.observedDeviceManager.removeActiveDeviceListener(this.activeDeviceListener);
                } catch (Throwable t) {
                }
            }
            this.observedDeviceManager = null;
            this.activeDeviceListener = null;
        }

        private void handleActiveDeviceState(TMDevice dev) {
            boolean validSelectedCarplay = dev != null && dev.isValid() && dev.isSelected() && dev.isCarplayDevice();
            this.startModeGate.clearDeferredBasesIfDeviceMismatch(
                validSelectedCarplay ? dev.getUniqueID() : null,
                validSelectedCarplay
            );
            CarPlayStartModeGate.SessionToken tok = this.startModeGate.getActiveSessionToken();
            if (tok == null) {
                return;
            }
            if (!validSelectedCarplay) {
                this.startModeGate.resetIfToken(tok.generation, tok.bindingEpoch, "active-device-lost");
                return;
            }
            if (tok.deviceKey != null && !tok.deviceKey.equals(dev.getUniqueID())) {
                this.startModeGate.resetIfToken(tok.generation, tok.bindingEpoch, "active-device-replaced");
                return;
            }
            TMDevice.ConnectionState cs = dev.connectionState();
            if (TMDevice.ConnectionState.NOT_ATTACHED.equals(cs)
                || TMDevice.ConnectionState.INVALID.equals(cs)) {
                this.startModeGate.resetIfToken(tok.generation, tok.bindingEpoch, "active-device-detached");
            } else if (TMDevice.ConnectionState.ACTIVE.equals(cs)
                && this.isServiceStartedDefinitelyTrue()) {
                this.startModeGate.notifyActivationSignal();
                if (this.startModeGate.hadRejectedActivation()) {
                    this.scheduleActivationRetry(tok.generation, tok.bindingEpoch, dev.getUniqueID());
                }
            }
        }

        private void retryRejectedActivationFromCurrentDevice() {
            CarPlayStartModeGate.SessionToken tok = this.startModeGate.getActiveSessionToken();
            if (tok == null || !this.startModeGate.hadRejectedActivation()) return;
            IDeviceManager dm = this.getDeviceManagerSafe();
            if (dm == null) return;
            try {
                TMDevice dev = dm.getActiveDevice();
                if (dev != null && dev.isValid() && dev.isSelected() && dev.isCarplayDevice()
                    && TMDevice.ConnectionState.ACTIVE.equals(dev.connectionState())
                    && (tok.deviceKey == null || tok.deviceKey.equals(dev.getUniqueID()))) {
                    this.scheduleActivationRetry(tok.generation, tok.bindingEpoch, dev.getUniqueID());
                }
            } catch (Throwable t) {
            }
        }

        private void scheduleActivationRetry(final long expectedGen, final long expectedEpoch, final TMDeviceID devId) {
            DispatcherBase disp = this.getDispatcherSafe();
            if (disp != null) {
                disp.execute(new AbstractDispatcherRunnable("carplayModeGate.retryActivation") {
                    public void run() {
                        CarPlayStartModeGate.SessionToken curTok =
                            CarplayDSIController.this.startModeGate.getActiveSessionToken();
                        if (curTok != null
                            && curTok.generation == expectedGen
                            && curTok.bindingEpoch == expectedEpoch
                            && CarplayDSIController.this.startModeGate.hadRejectedActivation()) {
                            CarplayDSIController.this.startModeGate.onDeviceActivated(devId);
                            CarplayDSIController.this.requestStartScreenIfDue();
                        }
                    }
                });
            } else {
                this.startModeGate.onDeviceActivated(devId);
            }
        }

        private boolean isServiceStartedDefinitelyTrue() {
            IStateHandler sh = this.resolveStateHandler();
            if (sh == null) return false;
            try {
                ReadOnlyProperty prop = sh.getServiceStartedProperty();
                return prop != null && Boolean.TRUE.equals(prop.get());
            } catch (Throwable t) {
                return false;
            }
        }

        private boolean checkActivationStillValid(Object startDeviceKey, Object eventDeviceKey) {
            if (startDeviceKey != null && eventDeviceKey != null && !startDeviceKey.equals(eventDeviceKey)) {
                return false;
            }
            IStateHandler sh = this.resolveStateHandler();
            if (sh != null) {
                try {
                    ReadOnlyProperty prop = sh.getServiceStartedProperty();
                    if (prop != null && !Boolean.TRUE.equals(prop.get())) {
                        return false;
                    }
                } catch (Throwable t) {
                    return false;
                }
            }
            IDeviceManager dm = this.getDeviceManagerSafe();
            if (dm == null) {
                return true;
            }
            TMDevice cur;
            try {
                cur = dm.getActiveDevice();
            } catch (Throwable t) {
                return false;
            }
            if (cur == null || !cur.isValid() || !cur.isCarplayDevice() || !cur.isSelected()) {
                return false;
            }
            if (!TMDevice.ConnectionState.ACTIVE.equals(cur.connectionState())) {
                return false;
            }
            TMDeviceID curId = cur.getUniqueID();
            if (eventDeviceKey != null && !eventDeviceKey.equals(curId)) {
                return false;
            }
            if (startDeviceKey != null && !startDeviceKey.equals(curId)) {
                return false;
            }
            return true;
        }

        private void runRebindCheck(long generation, long bindingEpoch) {
            boolean stillActive = false;
            boolean stillActivating = false;
            IDeviceManager dm = this.getDeviceManagerSafe();
            if (dm != null) {
                try {
                    TMDevice cur = dm.getActiveDevice();
                    Object startKey = this.startModeGate.getSessionDeviceKey();
                    if (cur != null && cur.isValid() && cur.isCarplayDevice() && cur.isSelected()
                        && (startKey == null || startKey.equals(cur.getUniqueID()))) {
                        TMDevice.ConnectionState cs = cur.connectionState();
                        if (TMDevice.ConnectionState.ACTIVE.equals(cs)
                            && this.isServiceStartedDefinitelyTrue()) {
                            stillActive = true;
                        } else if (TMDevice.ConnectionState.ACTIVATING.equals(cs)) {
                            stillActivating = true;
                        }
                    }
                } catch (Throwable t) {
                }
            }
            this.startModeGate.onRebindCheck(generation, bindingEpoch, stillActive, stillActivating);
        }

        private CarPlayStartModeGate.LiveState readLiveState() {
            IStateHandler sh = this.resolveStateHandler();
            if (sh == null) {
                return new CarPlayStartModeGate.LiveState(false, false, false, false, false);
            }
            try {
                TMState st = sh.getCurrentState();
                if (st == null) {
                    return new CarPlayStartModeGate.LiveState(false, false, false, false, false);
                }
                boolean screenRestricted =
                    st.isAccessRestricted(de.audi.app.terminalmode.statemachine.Resource.SCREEN);
                boolean audioRestricted =
                    st.isAccessRestricted(de.audi.app.terminalmode.statemachine.Resource.AUDIO_MEDIA);
                boolean audioPausedOrMuted =
                    st.isResourceStatePaused(de.audi.app.terminalmode.statemachine.Resource.AUDIO_MEDIA)
                    || st.isResourceStatePausedByMute(de.audi.app.terminalmode.statemachine.Resource.AUDIO_MEDIA);
                boolean screenOwnedByDevice =
                    st.isResourceOwnerDevice(de.audi.app.terminalmode.statemachine.Resource.SCREEN);
                return new CarPlayStartModeGate.LiveState(
                    true, screenRestricted, audioRestricted, audioPausedOrMuted, screenOwnedByDevice
                );
            } catch (Throwable t) {
                return new CarPlayStartModeGate.LiveState(false, false, false, false, false);
            }
        }

        private boolean isInsideManagerRequestConstraintsChange() {
            StackTraceElement[] st = new Throwable().getStackTrace();
            if (st == null) return false;
            int limit = st.length < 24 ? st.length : 24;
            for (int k = 0; k < limit; k++) {
                StackTraceElement e = st[k];
                if (e == null) continue;
                String cn = e.getClassName();
                if ("de.audi.app.terminalmode.smartphone.carplay.CarPlayDSIManager$RequestModeChangeCarPlay".equals(cn)) {
                    return false;
                }
                if ("requestConstraintsChange".equals(e.getMethodName())
                    && "de.audi.app.terminalmode.smartphone.carplay.CarPlayDSIManager".equals(cn)) {
                    return true;
                }
            }
            return false;
        }

        private boolean isScreenOwnedByDeviceNow() {
            CarPlayStartModeGate.LiveState st = this.readLiveState();
            return st.seeded && st.screenOwnedByDevice;
        }

        private int[] extractOwners(IDSIResource[] aidsiresource) {
            if (aidsiresource == null || aidsiresource.length == 0) return new int[0];
            int[] owners = new int[aidsiresource.length];
            for (int i = 0; i < aidsiresource.length; i++) {
                owners[i] = aidsiresource[i] != null ? aidsiresource[i].getOwner() : 0;
            }
            return owners;
        }

        /*
         * TMState still says MAINUNIT owns media audio at service start even when TerminalMode
         * already holds the entertainment focus (lastmode, or the boot claim in
         * CarPlayAudioFocusPolicy): stock ChangeState skips resource owners until the service
         * runs.  Sent as is, the first mode tells the phone that the car TAKEs main audio.  Send
         * what stock sends for a DEVICE owner instead (UNTAKE, same priority and constraints).
         * TMState itself stays untouched: its MAINUNIT->DEVICE edge on the first
         * updateMainAudioType is what requests the media connection.
         *
         * Auto-Play Music wants the iPhone's music whatever the car played last, so with it on the
         * slot is offered while USB or radio plays too: after a TAKE the iPhone did nothing with
         * the Play presses that followed (two connections in a car log).  With the focus held an
         * UNTAKE is enough: the iPhone took the audio by itself on every such connect.  While the
         * car plays it was not (car log): the iPhone left the audio with the car and ignored Play.
         * So the car starts with a BORROW then, and ends it once the session is ACTIVE (see
         * endStartLoan()); that hands main audio to the iPhone whether it wants to play or not.
         * The car's source keeps playing until then.  True: started with that BORROW.
         *
         * The same BORROW, with the focus held, keeps an iPhone that resumes by itself quiet until its
         * Bluetooth services have closed: it would pause again when they do (car log).  Every wireless
         * session starts so: at a cold start they only connect once CarPlay is ACTIVE.
         */
        private boolean offerHeldAudioToPhone(ResourceRequest[] requests, int[] owners) {
            boolean lent = false;
            for (int i = 0; i < requests.length; i++) {
                ResourceRequest r = requests[i];
                if (r == null || r.getResourceID() != CarPlayStartModeGate.RES_MAIN_AUDIO) continue;
                int type = r.getTransferType();
                boolean held = CarPlayAudioFocusPolicy.isHoldingFocusForPhone();
                CarPlayStartModeGate.LiveState live = this.readLiveState();
                boolean autoPlay = CarPlaySettingsUi.isAutoPlayEnabled();
                boolean offer = (held || autoPlay) && owners[i] == 1 && type == CarPlayStartModeGate.TRANSFER_TAKE
                    && live.seeded && !live.audioRestricted && !live.audioPausedOrMuted;
                boolean bluetooth = this.isWirelessDevice() || CarPlayBtProfileGuard.areServicesLeaving();
                if (offer && autoPlay && (!held || bluetooth) && !live.screenRestricted) {
                    /* Unborrow constraint 1: the iPhone may also take it any time before that. */
                    requests[i] = this.this$0.transferObjectFactory.createResourceRequest(
                        r.getResourceID(), CarPlayStartModeGate.TRANSFER_BORROW, 1, 0, 0, 1);
                    lent = true;
                } else if (offer) {
                    requests[i] = this.this$0.transferObjectFactory.createResourceRequest(
                        r.getResourceID(),
                        CarPlayStartModeGate.TRANSFER_UNTAKE,
                        r.getTransferPriority(),
                        r.getTakeConstraint(),
                        r.getBorrowConstraint(),
                        r.getUnborrowConstraint()
                    );
                    owners[i] = 2;
                }
                Log.w("StartAudio", "initial MAIN_AUDIO type=" + type + "->" + requests[i].getTransferType()
                    + " focusHeld=" + held + " autoPlay=" + autoPlay + " seeded=" + live.seeded
                    + " restricted=" + live.audioRestricted + " paused=" + live.audioPausedOrMuted
                    + " wireless=" + bluetooth);
            }
            return lent;
        }

        /** CarPlayApp learns of a new session only after startService. */
        private boolean isWirelessDevice() {
            IDeviceManager dm = this.getDeviceManagerSafe();
            if (dm == null) return false;
            try {
                TMDevice dev = dm.getActiveDevice();
                return dev != null && dev.isValid() && dev.isCarplayDevice()
                    && !TransportDevicePolicy.isWiredCarPlayDevice(dev);
            } catch (Throwable t) {
                return false;
            }
        }

        /** The session runs: give the iPhone the main audio that the start only borrowed. */
        private void endStartLoan() {
            if (!this.startLoan) return;
            this.startLoan = false;
            CarPlayMusicReturn audio = this.this$0.dsiCarPlayListener.musicReturn;
            boolean carHasAudio = audio.keepBorrow();
            if (!audio.endBorrow()) return;         /* ended meanwhile */
            Log.w("AutoPlay", "the car's source ends its loan of main audio, car has it=" + carHasAudio);
            if (!carHasAudio) return;               /* the iPhone took it by itself */
            this.requestModeChange(new IDSIAppState[0], new IDSIResource[]{new CarPlayResource(3, 2, 0)},
                CarPlayStartModeGate.REASON_START_LOAN_OVER);
        }

        private boolean hasScreenUnborrow(CarPlayStartModeGate.ResourceSnap[] snaps) {
            if (snaps == null) return false;
            for (int i = 0; i < snaps.length; i++) {
                if (snaps[i].resourceId == CarPlayStartModeGate.RES_MAIN_SCREEN
                    && snaps[i].transferType == CarPlayStartModeGate.TRANSFER_UNBORROW) {
                    return true;
                }
            }
            return false;
        }

        private void sendModeBatchNow(CarPlayStartModeGate.ModeBatch batch, boolean delayed) {
            ResourceRequest[] resReqs = CarPlayStartModeGate.toResourceRequests(batch.resources);
            AppStateRequest[] appReqs = CarPlayStartModeGate.toAppStateRequests(batch.appStates);
            CarplayDSILifecycleController.DSICarplayListenerImpl.TrackRollback rollback =
                this.this$0.dsiCarPlayListener.captureTrackRollback();
            this.this$0.dsiCarPlayListener.trackSubmittedResourceOwners(batch.resources, delayed);
            for (int i = 0; resReqs != null && i < resReqs.length; i++) {
                if (resReqs[i].getResourceID() == CarPlayStartModeGate.RES_MAIN_AUDIO) {
                    Log.i("StartAudio", "car MAIN_AUDIO type=" + resReqs[i].getTransferType()
                        + " reason=" + batch.reason);
                }
            }
            try {
                this.this$0.dsiCarplaySafe.requestModeChange(resReqs, appReqs, batch.reason);
            } catch (Throwable t) {
                this.this$0.dsiCarPlayListener.rollbackSubmittedResourceOwners(rollback);
                if (t instanceof RuntimeException) throw (RuntimeException)t;
                if (t instanceof Error) throw (Error)t;
                throw new RuntimeException(t.toString());
            }
        }

        private void sendUiZeroNow(long capturedUrlSeq) {
            String pendingUrl = this.this$0.dsiCarPlayListener.resolvePendingTelUrlForUiZero(
                capturedUrlSeq, System.currentTimeMillis()
            );
            if (pendingUrl == DSICarplayListenerImpl.PENDING_URL_CONSUMED) {
                /* The parked URL that this deferred requestUI(0) was carrying was already
                 * dispatched on screen hand-over; avoid emitting a redundant generic UI(0). */
                return;
            }
            /* A parked Home or app:<bundle> is dispatched on screen hand-over (trackScreenOwner);
             * never replace requestUI(0) with it while off-screen, otherwise an iOS drop of
             * app:<bundle> (e.g. Enhanced Integration disabled) leaves the CarPlay widget black. */
            if (pendingUrl != null && !DSICarplayListenerImpl.isDeferredScreenHandoverUrl(pendingUrl)) {
                this.this$0.dsiCarplaySafe.requestUI2(pendingUrl);
                return;
            }
            this.this$0.dsiCarplaySafe.requestUI(0);
        }

        public void startService(IDSIAppState[] aidsiappstate, IDSIResource[] aidsiresource) {
            this.this$0
                .logger
                .log(
                    1000000,
                    "[%1.startService] %2 %3",
                    LOGCLASS,
                    TerminalModeUtils.logAppStates(aidsiappstate),
                    TerminalModeUtils.logResources(aidsiresource)
                );
            ResourceRequest[] aresourcerequest = this.convertResource2DSIResourceRequest(aidsiresource, true);
            int[] aowners = this.extractOwners(aidsiresource);
            boolean lent = this.offerHeldAudioToPhone(aresourcerequest, aowners);
            AppStateRequest[] aappstaterequest = this.convertAppState2DSIAppStateRequest(aidsiappstate);
            byte b0 = 0;
            if (this.this$0.configuration.hasKnob()) {
                b0 |= 1;
            }

            if (this.this$0.configuration.hasTouchpad()) {
                b0 |= 8;
            }

            if (this.this$0.configuration.hasTouchscreenHigh()) {
                b0 |= 4;
            }

            if (this.this$0.configuration.hasTouchscreenLow()) {
                b0 |= 2;
            }

            ServiceConfiguration serviceconfiguration = new ServiceConfiguration();
            serviceconfiguration.initialAppState = aappstaterequest;
            serviceconfiguration.initialResources = aresourcerequest;
            serviceconfiguration.screenResolution = this.this$0.configuration.getDSICarPlayScreenResolution();
            serviceconfiguration.xOffset = this.this$0.configuration.getScreenOffsetX();
            serviceconfiguration.yOffset = this.this$0.configuration.getScreenOffsetY();
            serviceconfiguration.displayName = this.this$0.configuration.getScreenName();
            serviceconfiguration.useRightHandDrive = this.this$0.configuration.isRightHandDrive();
            int kbdTypeSnapshot = CursorPad.snapshotKeyboardType(this.this$0.fw);
            if (this.this$0.configuration instanceof de.audi.app.terminalmode.AbstractTerminalModeConfiguration) {
                int padRes = CursorPad.touchpadResolutionForType(kbdTypeSnapshot);
                serviceconfiguration.touchpadXResolution = padRes;
                serviceconfiguration.touchpadYResolution = padRes;
            } else {
                serviceconfiguration.touchpadXResolution = this.this$0.configuration.getTouchPadResolutionX();
                serviceconfiguration.touchpadYResolution = this.this$0.configuration.getTouchPadResolutionY();
            }
            serviceconfiguration.bluetoothIdentities = new String[0];
            serviceconfiguration.startInNightMode = this.this$0
                .tmManager
                .getNightDayModeHandler()
                .getRequestedNightMode();
            serviceconfiguration.physicalDisplayHeight = this.this$0.configuration.getCarPlayPhysicalDisplayHeight();
            serviceconfiguration.physicalDisplayWidth = this.this$0.configuration.getCarPlayPhysicalDisplayWidth();
            if (CursorPad.start(this.this$0.fw, this.this$0.configuration,
                    this.this$0.dsiCarplaySafe, kbdTypeSnapshot)) {
                b0 |= 4;
                if (serviceconfiguration.touchpadXResolution != 1024
                        || serviceconfiguration.touchpadYResolution != 1024) {
                    serviceconfiguration.touchpadXResolution = 1024;
                    serviceconfiguration.touchpadYResolution = 1024;
                }
            }
            try {
                ConsoleKeyCarPlay.install(this.this$0.fw);
            } catch (Throwable t) { }
            serviceconfiguration.inputFeatures = b0;
            if (3 == this.this$0.configuration.getDSICarPlayScreenResolution()) {
                serviceconfiguration.xResolution = this.this$0.configuration.getWindowResolutionX();
                serviceconfiguration.yResolution = this.this$0.configuration.getWindowResolutionY();
            }

            CarPlayStartModeGate.ResourceSnap[] initRes = CarPlayStartModeGate.snapshotResources(
                aresourcerequest, aowners, 0L
            );
            CarPlayStartModeGate.AppSnap[] initApps = CarPlayStartModeGate.snapshotAppStates(aappstaterequest);
            /* Capture live restriction/pause seed alongside the initial resource snapshot
             * so an RVC-off arriving while acquireStartPermit waits does not erase CN
             * restricted-start provenance before beginStart absorbs the queued release. */
            CarPlayStartModeGate.LiveState seed = this.readLiveState();
            this.pairedConstraintUiToken.set(null);
            CarPlayStartModeGate.WriterPermit permit = this.startModeGate.acquireStartPermit("startService");
            try {
                TMDeviceID startDevId = null;
                boolean alreadyActiveRebind = false;
                IDeviceManager dm = this.getDeviceManagerSafe();
                if (dm != null) {
                    try {
                        TMDevice cur = dm.getActiveDevice();
                        if (cur != null && cur.isValid() && cur.isCarplayDevice() && cur.isSelected()) {
                            startDevId = cur.getUniqueID();
                            if (TMDevice.ConnectionState.ACTIVE.equals(cur.connectionState())
                                && this.isServiceStartedDefinitelyTrue()) {
                                alreadyActiveRebind = true;
                            }
                        }
                    } catch (Throwable t) {
                    }
                }
                CarPlayStartModeGate.StartToken token = this.startModeGate.beginStart(
                    permit, initRes, initApps, seed, startDevId, alreadyActiveRebind
                );
                if (token == null) {
                    return;
                }
                this.this$0.dsiCarPlayListener.resetPlaybackState();
                this.startLoan = lent;
                if (lent) this.this$0.dsiCarPlayListener.musicReturn.onStartLoan();
                this.this$0.dsiCarPlayListener.trackRequestedScreenOwner(aidsiresource);
                /* A DSI rebind inside a running session is not a new connection. */
                if (!alreadyActiveRebind) this.this$0.dsiCarPlayListener.startScreen.arm();
                if (!this.startModeGate.isTokenCurrent(token)) {
                    return;
                }
                try {
                    this.this$0.dsiCarplaySafe.startService(serviceconfiguration);
                } catch (Throwable t) {
                    this.startModeGate.abortStart(token, t);
                    if (t instanceof RuntimeException) throw (RuntimeException)t;
                    if (t instanceof Error) throw (Error)t;
                    throw new RuntimeException(t.toString());
                }
                this.startModeGate.completeStart(token);
                if (!alreadyActiveRebind) {
                    this.startAutoPlay();
                } else if (lent && this.this$0.dsiCarPlayListener.musicReturn.endBorrow()) {
                    /* No auto-play follows a rebind: end the loan with the start. */
                    this.startLoan = false;
                    this.requestModeChange(new IDSIAppState[0], new IDSIResource[]{new CarPlayResource(3, 2, 0)},
                        CarPlayStartModeGate.REASON_START_LOAN_OVER);
                }
            } finally {
                this.releaseWriter(permit);
            }
            if (this.this$0.logger.isDebug2()) {
                this.this$0
                    .logger
                    .log(
                        100000000,
                        "[%1.startService] %3 -- %2",
                        LOGCLASS,
                        CarplayUtils.logModeRequest(aresourcerequest, aappstaterequest),
                        serviceconfiguration
                    );
            }
        }

        public void stopService() {
            this.resetGate("stopService");
            CursorPad.ending(this.this$0.dsiCarplaySafe);
            this.this$0.logger.log(1000000, "[%1.stopService]", LOGCLASS);
            this.this$0.seekHold.reset();
            this.this$0.dsiCarPlayListener.resetPlaybackState();
        }

        public void postButtonEvent(int i, int j) {
            this.this$0.logger.log(1000000, "[%1.requestButtonEvent] %2 %3", LOGCLASS, i, j);
            CarPlayAutoPlay.noteUserInput();
            boolean seeking = this.this$0.seekHold.onButton(i, j);
            if ((i == SeekHold.SEEK_FORWARD || i == SeekHold.SEEK_BACKWARD)
                    && this.this$0.dsiCarPlayListener != null) {
                /* The phone gets all media keys in one report: a Play press would end the hold. */
                this.this$0.dsiCarPlayListener.autoPlay.onSeek(
                    seeking || this.this$0.seekHold.isBusy(), System.currentTimeMillis());
            }
            if (this.this$0.seekHold.takesOver(i, j)) return;
            this.this$0.dsiCarplaySafe.postButtonEvent(this.mapButtonId(i), this.mapButtonState(j));
        }

        public void postDSICarplayButtonEvent(int i, int j) {
            /* Stock MFL phone keys (CarPlayDSIManager hook/hangup/flash).  While the
             * cluster tab shows CarPlay calls the VC may deliver the same Tel press
             * over BAP; keep only the first of the two. */
            if (GatedPhoneService.dropStockPhoneKey(i, j)) return;
            this.this$0.dsiCarplaySafe.postButtonEvent(i, j);
        }

        public void responseBTDeactivation() {
            this.this$0.logger.log(1000000, "[%1.responseBTDeactivation]", LOGCLASS);
            this.this$0.dsiCarplaySafe.responseBTDeactivation();
        }

        public void requestUI(int i) {
            this.this$0.logger.log(1000000, "[%1.requestUI]", LOGCLASS);
            int mapped = this.mapUIId(i);
            if (mapped != 0) {
                this.pairedConstraintUiToken.set(null);
                this.this$0.dsiCarplaySafe.requestUI(mapped);
                return;
            }
            long[] paired = (long[])this.pairedConstraintUiToken.get();
            this.pairedConstraintUiToken.set(null);
            if (paired != null && paired.length >= 5 && paired[4] == 1L
                && !isInsideManagerRequestConstraintsChange()) {
                /* The paired CarPlayDSIManager.requestConstraintsChange() call returned
                 * without calling requestUI(0) (e.g. SCREEN owner flipped to MAINUNIT);
                 * do not let its stale token downgrade a later explicit requestUI(0). */
                paired = null;
            }
            boolean autoRestore = (paired != null);
            long expectedGen = paired != null ? paired[0] : -1L;
            long expectedEpoch = paired != null ? paired[1] : -1L;
            long dependsOnSeq = (paired != null && paired.length >= 3) ? paired[2] : 0L;
            long expectedCancelUiRev = (paired != null && paired.length >= 4) ? paired[3] : -1L;
            long capturedUrlSeq = this.this$0.dsiCarPlayListener.getActivePendingTelUrlSeq(System.currentTimeMillis());
            this.startModeGate.submitUiZero(
                autoRestore, expectedGen, expectedEpoch, dependsOnSeq, capturedUrlSeq, expectedCancelUiRev
            );
        }

        public void requestModeChange(IDSIAppState[] aidsiappstate, IDSIResource[] aidsiresource, String s) {
            this.pairedConstraintUiToken.set(null);
            /* In CarPlayDSIManager's PAUSED -> PAUSED_BY_MUTE transition (triggered when
             * AudioProcess delivers pauseConnection(162) just before startConnection(8)
             * on volume=0), stock sends "Audio_Media: Paused -> Paused by mute" (BORROW,
             * unborrowConstraint=USER_ANY) and immediately follows it with
             * "Audio_Media: Borrow -> Unborrow" (UNBORROW). Sending UNBORROW second
             * returns MainAudio to the iPhone while muted, causing playback to resume and
             * bounce. Suppress that erroneous UNBORROW so MainAudio stays borrowed. */
            if ("Audio_Media: Borrow -> Unborrow".equals(s)) {
                this.this$0.logger.log(
                    1000000,
                    "[%1.requestModeChange] suppress erroneous unborrow on PAUSED -> PAUSED_BY_MUTE",
                    LOGCLASS
                );
                return;
            }
            if ("audio paused".equals(s) && shouldKeepAudioFocusOnRelease()) {
                this.this$0.logger.log(
                    1000000,
                    "[%1.requestModeChange] suppress audio paused unborrow during CarPlay call/speech",
                    LOGCLASS
                );
                return;
            }
            this.this$0
                .logger
                .log(
                    1000000,
                    "[%1.requestModeChange] %2 %3",
                    LOGCLASS,
                    TerminalModeUtils.logAppStates(aidsiappstate),
                    TerminalModeUtils.logResources(aidsiresource)
                );
            ResourceRequest[] aresourcerequest = this.convertResource2DSIResourceRequest(aidsiresource, false);
            if (AUDIO_RELEASE.equals(s) || CarPlayStartModeGate.REASON_START_LOAN_OVER.equals(s)) {
                aresourcerequest[0] = this.endOfLoan(aresourcerequest[0].getResourceID());
            } else if (this.lendMainAudio(aresourcerequest, aidsiresource, s)) {
                /* The car's source keeps main audio; the rest of the request goes out. */
                int keep = 0;
                for (int i = 0; i < aresourcerequest.length; i++) {
                    if (!isMainAudio(aresourcerequest[i])) keep++;
                }
                if (keep == 0 && (aidsiappstate == null || aidsiappstate.length == 0)) return;
                ResourceRequest[] requests = new ResourceRequest[keep];
                IDSIResource[] resources = new IDSIResource[keep];
                for (int i = 0, n = 0; i < aresourcerequest.length; i++) {
                    if (isMainAudio(aresourcerequest[i])) continue;
                    requests[n] = aresourcerequest[i];
                    resources[n++] = aidsiresource[i];
                }
                aresourcerequest = requests;
                aidsiresource = resources;
            }
            if (AUDIO_OFFER.equals(s) || AUDIO_UNTAKE.equals(s)) {
                /* TAKE on user priority (1), with the constraints of the session start (1, 1): the iPhone
                 * may take or borrow any time, not only on a user action (2).
                 * UNTAKE has neither priority nor constraints. */
                boolean offer = AUDIO_OFFER.equals(s);
                for (int i = 0; i < aresourcerequest.length; i++) {
                    int id = aresourcerequest[i].getResourceID();
                    aresourcerequest[i] = offer
                        ? this.this$0.transferObjectFactory.createResourceRequest(
                            id, CarPlayStartModeGate.TRANSFER_TAKE, 1, 1, 1, 0)
                        : this.this$0.transferObjectFactory.createResourceRequest(
                            id, CarPlayStartModeGate.TRANSFER_UNTAKE, 0, 0, 0, 0);
                }
            }
            AppStateRequest[] aappstaterequest = this.convertAppState2DSIAppStateRequest(aidsiappstate);
            long ownerRev = this.this$0.dsiCarPlayListener.getScreenOwnerRevision();
            CarPlayStartModeGate.ResourceSnap[] resSnaps = CarPlayStartModeGate.snapshotResources(
                aresourcerequest, this.extractOwners(aidsiresource), ownerRev
            );
            CarPlayStartModeGate.AppSnap[] appSnaps = CarPlayStartModeGate.snapshotAppStates(aappstaterequest);
            boolean isConstraintScreenRelease = "requestConstraintsChange".equals(s)
                && this.hasScreenUnborrow(resSnaps);
            boolean fromMgrConstraint = isConstraintScreenRelease && isInsideManagerRequestConstraintsChange();
            boolean isPairedCandidate = isConstraintScreenRelease
                && (fromMgrConstraint || this.isScreenOwnedByDeviceNow());
            CarPlayStartModeGate.DeferResult dr = this.startModeGate.submitModeChange(resSnaps, appSnaps, s);
            if (dr.pairedQueueEligible && isPairedCandidate
                && (fromMgrConstraint || dr.deferred || this.isScreenOwnedByDeviceNow())) {
                this.pairedConstraintUiToken.set(
                    new long[]{dr.generation, dr.bindingEpoch, dr.seq, dr.cancelUiRevision, fromMgrConstraint ? 1L : 0L}
                );
            }
            if (this.this$0.logger.isDebug2()) {
                this.this$0
                    .logger
                    .log(
                        100000000,
                        "[%1.requestModeChange] %2",
                        LOGCLASS,
                        CarplayUtils.logModeRequest(aresourcerequest, aappstaterequest)
                    );
            }
        }

        private boolean isMainAudio(ResourceRequest r) {
            return r != null && r.getResourceID() == CarPlayStartModeGate.RES_MAIN_AUDIO;
        }

        /** As stock ends a pause ("audio play"). */
        private ResourceRequest endOfLoan(int id) {
            return this.this$0.transferObjectFactory.createResourceRequest(
                id, CarPlayStartModeGate.TRANSFER_UNBORROW, 1, 0, 1, 1);
        }

        /**
         * With Auto-Play Music on, a source of the car borrows main audio instead of taking it for
         * good, so that the iPhone plays on afterwards; see CarPlayMusicReturn.  Changes the requests
         * in place.  True: a call or a pause ends, but the car's source still plays, so main audio
         * must not go to the iPhone.
         */
        private boolean lendMainAudio(ResourceRequest[] requests, IDSIResource[] resources, String reason) {
            if (AUDIO_OFFER.equals(reason) || AUDIO_UNTAKE.equals(reason)) return false;
            CarPlayMusicReturn audio = this.this$0.dsiCarPlayListener.musicReturn;
            boolean keep = false;
            for (int i = 0; i < requests.length; i++) {
                if (!isMainAudio(requests[i])) continue;
                int id = requests[i].getResourceID();
                switch (requests[i].getTransferType()) {
                    case CarPlayStartModeGate.TRANSFER_TAKE:
                        if (audio.borrowInstead("user action".equals(reason)
                                && CarPlaySettingsUi.isAutoPlayEnabled()
                                && this.startModeGate.getState() == CarPlayStartModeGate.STATE_ACTIVE)) {
                            /* The terms of "audio paused": the iPhone gets it back on a user action. */
                            requests[i] = this.this$0.transferObjectFactory.createResourceRequest(
                                id, CarPlayStartModeGate.TRANSFER_BORROW, 1, 0, 0, 2);
                        }
                        break;
                    case CarPlayStartModeGate.TRANSFER_UNTAKE:
                        if (audio.endBorrow()) requests[i] = this.endOfLoan(id);
                        break;
                    case CarPlayStartModeGate.TRANSFER_BORROW:
                        audio.onOtherBorrow();
                        break;
                    case CarPlayStartModeGate.TRANSFER_UNBORROW:
                        if (audio.keepBorrow()) {
                            keep = true;
                            Log.w("StartAudio", "the car's source keeps main audio after: " + reason);
                        }
                        break;
                    default:
                        break;
                }
            }
            return keep;
        }

        public void responseUpdateMode(IDSIResource[] aidsiresource, IDSIAppState[] aidsiappstate) {
            this.this$0
                .logger
                .log(
                    1000000,
                    "[%1.responseModeChange] %2 %3",
                    LOGCLASS,
                    TerminalModeUtils.logAppStates(aidsiappstate),
                    TerminalModeUtils.logResources(aidsiresource)
                );
            this.this$0
                .dsiCarplaySafe
                .responseUpdateMode(this.convertResource2DSI(aidsiresource), this.convertAppState2DSI(aidsiappstate));
        }

        public void requestSIRIAction(SiriAction siriaction) {
            this.this$0.logger.log(1000000, "[%1.requestSIRIAction] %2", LOGCLASS, siriaction);
            this.this$0.dsiCarplaySafe.requestSIRIAction(siriaction);
        }

        public void requestNightMode(boolean flag) {
            this.this$0.logger.log(1000000, "[%1.requestNightMode] %2", LOGCLASS, Boolean.toString(flag));
            this.this$0.dsiCarplaySafe.requestNightMode(flag);
        }

        private AppState[] convertAppState2DSI(IDSIAppState[] aidsiappstate) {
            this.this$0.logger.log(10000000, "[%1.convertAppState2DSI]", LOGCLASS);
            AppState[] aappstate = new AppState[aidsiappstate.length];

            for (int i = 0; i < aidsiappstate.length; i++) {
                aappstate[i] = this.this$0
                    .transferObjectFactory
                    .createAppState(
                        aidsiappstate[i].getDSIAppStateId(),
                        aidsiappstate[i].getDSIOwner(),
                        aidsiappstate[i].getDSISpeechMode()
                    );
            }

            return aappstate;
        }

        private AppStateRequest[] convertAppState2DSIAppStateRequest(IDSIAppState[] aidsiappstate) {
            this.this$0.logger.log(10000000, "[%1.convertAppState2DSI]", LOGCLASS);
            AppStateRequest[] aappstaterequest = new AppStateRequest[aidsiappstate.length];

            for (int i = 0; i < aidsiappstate.length; i++) {
                aappstaterequest[i] = this.this$0
                    .transferObjectFactory
                    .createAppStateRequest(
                        aidsiappstate[i].getDSIAppStateId(),
                        aidsiappstate[i].getOwner() == 1,
                        aidsiappstate[i].getDSISpeechMode()
                    );
            }

            return aappstaterequest;
        }

        private Resource[] convertResource2DSI(IDSIResource[] aidsiresource) {
            this.this$0.logger.log(10000000, "[%1.convertResource2DSI]", LOGCLASS);
            Resource[] aresource = new Resource[aidsiresource.length];

            for (int i = 0; i < aidsiresource.length; i++) {
                aresource[i] = this.this$0
                    .transferObjectFactory
                    .createResource(aidsiresource[i].getDSIResourceId(), aidsiresource[i].getDSIResourceOwner());
            }

            return aresource;
        }

        private ResourceRequest[] convertResource2DSIResourceRequest(IDSIResource[] aidsiresource, boolean flag) {
            this.this$0.logger.log(10000000, "[%1.convertResource2DSI]", LOGCLASS);
            ResourceRequest[] aresourcerequest = new ResourceRequest[aidsiresource.length];

            for (int i = 0; i < aidsiresource.length; i++) {
                int j = aidsiresource[i].getDSITakeType(flag);
                this.this$0
                    .logger
                    .log(
                        1000000,
                        "[%1.convertResource2DSIResourceRequest] %2 %3",
                        LOGCLASS,
                        aidsiresource[i].getResourceId(),
                        j
                    );
                aresourcerequest[i] = this.this$0
                    .transferObjectFactory
                    .createResourceRequest(
                        aidsiresource[i].getDSIResourceId(),
                        aidsiresource[i].getOwner() == 1 ? j : CarplayUtils.getInvertTransferType(j),
                        aidsiresource[i].getDSITransferPriority(flag),
                        aidsiresource[i].getDSITakeConstraint(flag),
                        aidsiresource[i].getDSIBorrowConstraint(flag),
                        aidsiresource[i].getDSIUnborrowConstraint(flag)
                    );
            }

            return aresourcerequest;
        }

        private int mapButtonState(int i) {
            switch (i) {
                case 1:
                    return 0;
                case 2:
                    return 1;
                default:
                    this.this$0.logger.log(100000, "[%1.mapButtonState] %2 unknown", LOGCLASS, i);
                    return 1;
            }
        }

        private int mapButtonId(int i) {
            switch (i) {
                case 1:
                    return 4;
                case 2:
                    return 9;
                case 3:
                    return 10;
                case 4:
                    return 11;
                case 5:
                    return 12;
                case 6:
                    return 19;
                case 7:
                    return 18;
                default:
                    this.this$0.logger.log(100000, "[%1.mapButtonId] %2 unknown", LOGCLASS, i);
                    return 0;
            }
        }

        private int mapUIId(int i) {
            if (1 == i) {
                return 1;
            }

            if (0 == i) {
                return 0;
            }

            this.this$0.logger.log(100000, "[%1.mapUIId] %2 unknown", LOGCLASS, i);
            return 0;
        }

        public void callNumber(String s) {
            this.cancelPendingUi();
            Buffer buffer = new Buffer();
            buffer.append(DSI_TEL_IDENTIFIER);
            buffer.append(s);
            this.this$0.dsiCarplaySafe.requestUI2(buffer.toString());
        }

        public void endCall() {
            this.this$0.logger.log(1000000, "[%1.endCall] ending carplay call via BUTTON_END_CALL", LOGCLASS);
            this.this$0.dsiCarplaySafe.postButtonEvent(14, 0);
            this.this$0.dsiCarplaySafe.postButtonEvent(14, 1);
        }
    }

    public static class DSICarplayListenerImpl implements DSICarplayListener {
        private static final String LOGCLASS = "DSICarplayListenerImpl";
        private final LogChannel logger;
        private final DispatcherBase dispatcher;
        private final IEventBus eventBus;
        private final IContext context;
        private ICarplayDSIControllerListener dioDSIControllerListener;
        private volatile TrackPlayPositionEvent notifiedPlayPosition;
        private volatile SeekHold seekHold;   /* set by the controller */
        private volatile PlaybackInfoChangedEvent.PlaybackState notifiedPlaybackState;
        private volatile String notifiedPlaybackApp;
        private volatile boolean screenOwnedByDevice;
        private final Object screenOwnerLock = new Object();
        private long screenOwnerRevision;
        private final Object mainAudioLock = new Object();
        private int lastForwardedAudioType;
        private long mainAudioRevision;
        private volatile String pendingTelUrl;
        private volatile long pendingTelUrlMs;
        private final Object pendingUrlLock = new Object();
        private long pendingTelUrlSeq;
        private long consumedTelUrlSeq;
        private DSICarplaySafe dsiCarplaySafe;
        private final PlayPositionLogger playPositionLogger;
        final CarPlayStartScreen startScreen = new CarPlayStartScreen();
        final CarPlayWakeResume wakeResume = new CarPlayWakeResume();
        final CarPlayAutoPlay autoPlay = new CarPlayAutoPlay();
        final CarPlayMusicReturn musicReturn = new CarPlayMusicReturn();
        private volatile Runnable startScreenCheck;

        void setStartScreenCheck(Runnable check) {
            this.startScreenCheck = check;
        }

        void setDsiCarplaySafe(DSICarplaySafe dsi) {
            this.dsiCarplaySafe = dsi;
        }

        boolean isScreenOwnedByDevice() {
            return this.screenOwnedByDevice;
        }

        void setPendingTelUrl(String url) {
            synchronized (this.pendingUrlLock) {
                this.pendingTelUrl = url;
                this.pendingTelUrlMs = url != null ? System.currentTimeMillis() : 0L;
                if (url != null) {
                    this.pendingTelUrlSeq++;
                }
            }
        }

        long getActivePendingTelUrlSeq(long nowMs) {
            synchronized (this.pendingUrlLock) {
                String url = this.pendingTelUrl;
                if (url != null && !ConsoleKeyCarPlay.URL_HOME.equals(url)
                    && (nowMs - this.pendingTelUrlMs) < 5000L) {
                    return this.pendingTelUrlSeq;
                }
                return 0L;
            }
        }

        static final String PENDING_URL_CONSUMED = new String("CONSUMED");

        static boolean isDeferredScreenHandoverUrl(String url) {
            return ConsoleKeyCarPlay.URL_HOME.equals(url)
                || (url != null && url.regionMatches(true, 0, "app:", 0, 4));
        }

        String resolvePendingTelUrlForUiZero(long capturedUrlSeq, long nowMs) {
            synchronized (this.pendingUrlLock) {
                if (capturedUrlSeq > 0L && this.consumedTelUrlSeq == capturedUrlSeq) {
                    return PENDING_URL_CONSUMED;
                }
                String url = this.pendingTelUrl;
                if (url != null && (nowMs - this.pendingTelUrlMs) < 5000L) {
                    return url;
                }
                this.pendingTelUrl = null;
                return null;
            }
        }

        boolean wasPendingTelUrlConsumed(long seq) {
            if (seq <= 0L) return false;
            synchronized (this.pendingUrlLock) {
                return this.consumedTelUrlSeq == seq;
            }
        }

        String peekPendingTelUrl(long nowMs) {
            synchronized (this.pendingUrlLock) {
                String url = this.pendingTelUrl;
                if (url != null && (nowMs - this.pendingTelUrlMs) < 5000L) {
                    return url;
                }
                this.pendingTelUrl = null;
                return null;
            }
        }

        String consumePendingTelUrl(long nowMs) {
            synchronized (this.pendingUrlLock) {
                String url = this.peekPendingTelUrl(nowMs);
                if (url != null) {
                    this.consumedTelUrlSeq = this.pendingTelUrlSeq;
                }
                this.pendingTelUrl = null;
                return url;
            }
        }

        static final class TrackRollback {
            final boolean screenOwned;
            final long screenRev;
            final int audioType;
            final long audioRev;

            TrackRollback(boolean screenOwned, long screenRev, int audioType, long audioRev) {
                this.screenOwned = screenOwned;
                this.screenRev = screenRev;
                this.audioType = audioType;
                this.audioRev = audioRev;
            }
        }

        TrackRollback captureTrackRollback() {
            boolean so;
            long sr;
            synchronized (this.screenOwnerLock) {
                so = this.screenOwnedByDevice;
                sr = this.screenOwnerRevision;
            }
            int at;
            long ar;
            synchronized (this.mainAudioLock) {
                at = this.lastForwardedAudioType;
                ar = this.mainAudioRevision;
            }
            return new TrackRollback(so, sr, at, ar);
        }

        void rollbackSubmittedResourceOwners(TrackRollback rb) {
            if (rb == null) return;
            synchronized (this.screenOwnerLock) {
                if (this.screenOwnerRevision == rb.screenRev) {
                    this.screenOwnedByDevice = rb.screenOwned;
                }
            }
            synchronized (this.mainAudioLock) {
                if (this.mainAudioRevision == rb.audioRev) {
                    this.lastForwardedAudioType = rb.audioType;
                }
            }
        }

        long getScreenOwnerRevision() {
            synchronized (this.screenOwnerLock) {
                return this.screenOwnerRevision;
            }
        }

        void trackRequestedScreenOwner(IDSIResource[] aidsiresource) {
            if (aidsiresource == null) return;
            for (int i = 0; i < aidsiresource.length; i++) {
                IDSIResource r = aidsiresource[i];
                if (r != null && r.getDSIResourceId() == 2) {
                    /* owner 1 = MAINUNIT, owner 2 = DEVICE */
                    synchronized (this.screenOwnerLock) {
                        this.screenOwnedByDevice = (r.getOwner() != 1);
                    }
                } else if (r != null && r.getDSIResourceId() == 1 && r.getOwner() == 1) {
                    /* MMI explicitly taking/borrowing RESOURCE_MAIN_AUDIO (e.g. mute or source
                     * switch): allow the subsequent updateMainAudioType(0) to pass immediately. */
                    synchronized (this.mainAudioLock) {
                        this.lastForwardedAudioType = 0;
                    }
                }
            }
        }

        void trackSubmittedResourceOwners(CarPlayStartModeGate.ResourceSnap[] snaps, boolean deferred) {
            if (snaps == null) return;
            for (int i = 0; i < snaps.length; i++) {
                CarPlayStartModeGate.ResourceSnap r = snaps[i];
                if (r == null) continue;
                if (r.resourceId == CarPlayStartModeGate.RES_MAIN_SCREEN) {
                    boolean owned = (r.origOwner != 1);
                    synchronized (this.screenOwnerLock) {
                        if (!deferred) {
                            this.screenOwnedByDevice = owned;
                        } else if (this.screenOwnerRevision == r.submittedScreenOwnerRev) {
                            /* Never let a deferred UNBORROW's pOwner=1 prediction overwrite
                             * an active DEVICE screen ownership; let the real report decide. */
                            if (r.transferType != CarPlayStartModeGate.TRANSFER_UNBORROW
                                || !this.screenOwnedByDevice) {
                                this.screenOwnedByDevice = owned;
                            }
                        }
                    }
                } else if (r.resourceId == CarPlayStartModeGate.RES_MAIN_AUDIO && r.origOwner == 1) {
                    synchronized (this.mainAudioLock) {
                        this.lastForwardedAudioType = 0;
                    }
                }
            }
        }

        private void trackScreenOwner(Resource[] aresource) {
            if (aresource == null) return;
            for (int i = 0; i < aresource.length; i++) {
                Resource r = aresource[i];
                if (r != null && r.getResourceID() == 2) {
                    boolean owned = (r.getOwner() == 2);
                    synchronized (this.screenOwnerLock) {
                        this.screenOwnedByDevice = owned;
                        this.screenOwnerRevision++;
                    }
                    this.startScreen.onScreenReported(owned);
                    if (owned && this.dsiCarplaySafe != null) {
                        String url = consumePendingTelUrl(System.currentTimeMillis());
                        if (url != null) {
                            this.startScreen.cancel("another screen was opened");
                            this.autoPlay.onScreenOpened(System.currentTimeMillis());
                        }
                        if (ConsoleKeyCarPlay.URL_HOME.equals(url)) {
                            this.dsiCarplaySafe.postButtonEvent(2, 0);
                            this.dsiCarplaySafe.postButtonEvent(2, 1);
                        } else if (url != null) {
                            this.dsiCarplaySafe.requestUI2(url);
                        }
                    }
                } else if (r != null && r.getResourceID() == 1 && r.getOwner() == 2) {
                    this.wakeResume.onAudioOwner(2, System.currentTimeMillis());
                    this.autoPlay.onAudioOwner(true, System.currentTimeMillis());
                    this.musicReturn.onAudioOwner(r.getOwner());
                } else if (r != null && r.getResourceID() == 1) {
                    this.wakeResume.onAudioOwner(r.getOwner(), System.currentTimeMillis());
                    this.autoPlay.onAudioOwner(false, System.currentTimeMillis());
                    this.musicReturn.onAudioOwner(r.getOwner());
                    /* No type is reported when the iPhone's speech stream ends (seen in a car). */
                    if (r.getOwner() == 1) {
                        mainAudioPhone = false;
                        noteMainAudioPhoneOrSpeech(false);
                    }
                    synchronized (this.mainAudioLock) {
                        this.lastForwardedAudioType = 0;
                        this.mainAudioRevision++;
                    }
                }
            }
        }

        private IResource[] convertResource(Resource[] aresource) {
            IResource[] airesource = new IResource[aresource.length];

            for (int i = 0; i < aresource.length; i++) {
                airesource[i] = new CarPlayResource(aresource[i]);
            }

            this.logger.log(10000000, "[%1.convertResource] %2", LOGCLASS, Arrays2.toString(airesource));
            return airesource;
        }

        private IAppState[] convertAppState(AppState[] aappstate) {
            IAppState[] aiappstate = new IAppState[aappstate.length];
            boolean flag = false;
            boolean phoneOrSpeech = false;

            for (int i = 0; i < aappstate.length; i++) {
                /* Narrow navignore seam: suppress only incoming CarPlay NAVI ownership (ID 2).
                 * Keep AppState itself stock so PHONE/SPEECH and outgoing DSI serialization retain
                 * their original semantics. TMState ignores appStateId 0. */
                if (aappstate[i] != null && aappstate[i].getAppStateID() == 2) {
                    aiappstate[i] = new CarPlayAppState(0, 0, 0);
                    continue;
                }
                if (aappstate[i].getAppStateID() == 1 && aappstate[i].getOwner() == 2) {
                    flag = true;
                    phoneOrSpeech = true;
                } else if (aappstate[i].getAppStateID() == 3 && aappstate[i].getOwner() == 2) {
                    phoneOrSpeech = true;
                }

                if (!flag || aappstate[i].getAppStateID() != 3) {
                    aiappstate[i] = new CarPlayAppState(aappstate[i]);
                }
            }

            this.logger.log(10000000, "[%1.convertAppState] %2", LOGCLASS, Arrays2.toString(aiappstate));
            appStatePhone = flag;
            noteAppStatePhoneOrSpeech(phoneOrSpeech);
            return aiappstate;
        }

        public DSICarplayListenerImpl(
            LogChannel logchannel, DispatcherBase dispatcherbase, IEventBus ieventbus, IContext icontext
        ) {
            this.logger = logchannel;
            this.dispatcher = dispatcherbase;
            this.eventBus = ieventbus;
            this.context = icontext;
            this.notifiedPlayPosition = new TrackPlayPositionEvent(-1, -1);
            this.playPositionLogger = new PlayPositionLogger(
                new PlayPositionLoggerConfiguration()
                    .setPlayPositionLogEvent(
                        PlayPositionEvent.STARTUP, new PlayPositionLogEvent(logchannel, 1000000, 3)
                    )
                    .setPlayPositionLogEvent(
                        PlayPositionEvent.PLAYBACK_STATE_CHANGED, new PlayPositionLogEvent(logchannel, 1000000, 2)
                    )
                    .setPlayPositionLogEvent(
                        PlayPositionEvent.TRACK_CHANGED, new PlayPositionLogEvent(logchannel, 1000000, 3)
                    )
                    .setPlayPositionLogEvent(
                        PlayPositionEvent.ILLEGAL_PLAYPOSITION, new PlayPositionLogEvent(logchannel, 10000, 3)
                    )
                    .setPlayPositionLogEvent(
                        PlayPositionEvent.TO_LATE_PLAYPOSITION, new PlayPositionLogEvent(logchannel, 10000, 3)
                    )
            );
        }

        public void init() {
            this.notifiedPlaybackState = null;
            this.notifiedPlaybackApp = null;
            this.dioDSIControllerListener = (ICarplayDSIControllerListener)this.context
                .get(
                    SmartphoneManager.SmartphoneType.CARPLAY,
                    ICarplayDSIControllerListener.class
                );
        }

        void feedAutoPlay(PlaybackInfoChangedEvent.PlaybackState state) {
            boolean playing = state != PlaybackInfoChangedEvent.PlaybackState.PAUSED
                && state != PlaybackInfoChangedEvent.PlaybackState.STOPPED;
            this.autoPlay.onPlayback(playing, System.currentTimeMillis());
            this.musicReturn.onPlayback(playing);
        }

        void resetScreenOwnership() {
            this.startScreen.cancel("session reset");
            synchronized (this.screenOwnerLock) {
                this.screenOwnedByDevice = false;
                this.screenOwnerRevision++;
            }
            synchronized (this.pendingUrlLock) {
                this.pendingTelUrl = null;
                this.pendingTelUrlMs = 0L;
            }
        }

        void resetPlaybackState() {
            this.notifiedPlaybackState = null;
            this.notifiedPlaybackApp = null;
            /* Not in resetScreenOwnership(): the late clean-up of a wired session calls that too,
             * and must not end the job of the wireless session that replaced it. */
            this.autoPlay.cancel("session reset");
            this.wakeResume.reset();
            this.musicReturn.reset();
            this.resetScreenOwnership();
            synchronized (this.mainAudioLock) {
                this.lastForwardedAudioType = 0;
                this.mainAudioRevision++;
            }
            appStatePhoneOrSpeech = false;
            mainAudioPhoneOrSpeech = false;
            appStatePhone = false;
            mainAudioPhone = false;
            lastPhoneOrSpeechAudioMs = 0L;
            com.luka.carplay.rgd.NativeRouteStop.onNavigationOwner(0);
        }

        public void updateMode(Resource[] aresource, AppState[] aappstate, int i) {
            com.luka.carplay.core.CarPlayFuelSearch.updateMode(aappstate, i);
            com.luka.carplay.rgd.NativeRouteStop.onModeUpdate(aappstate, i);
            if (!this.isValid(i)) {
                this.logger.log(10000000, "<- [%1.updateMode] Invalid.", LOGCLASS);
            } else {
                this.trackScreenOwner(aresource);
                final IAppState[] aiappstate = this.convertAppState(aappstate);
                final IResource[] airesource = this.convertResource(aresource);
                this.dispatcher
                    .execute(
                        new AbstractDispatcherRunnable("digitalIpodOutListener.updateMode") {
                            private final IAppState[] val$appStateList;
                            private final IResource[] val$resourceList;
                            private final CarplayDSILifecycleController.DSICarplayListenerImpl this$0;

                            {
                                this.this$0 = DSICarplayListenerImpl.this;
                                this.val$appStateList = aiappstate;
                                this.val$resourceList = airesource;
                            }

                            public void run() {
                                if (this.this$0.logger.isDebug()) {
                                    this.this$0
                                        .logger
                                        .log(
                                            1000000,
                                            "<- [%1.updateMode] %2 %3",
                                            "DSICarplayListenerImpl",
                                            TerminalModeUtils.logAppStates(this.val$appStateList),
                                            TerminalModeUtils.logResources(this.val$resourceList)
                                        );
                                }

                                this.this$0
                                    .dioDSIControllerListener
                                    .updateMode(this.val$appStateList, this.val$resourceList);
                                /* After the stock HMI has processed the hand-over. */
                                Runnable check = this.this$0.startScreenCheck;
                                if (check != null) check.run();
                            }
                        }
                    );
            }
        }

        public void responseModeChange(Resource[] aresource, AppState[] aappstate, int i) {
            if (this.isValid(i)) {
                this.trackScreenOwner(aresource);
            }
        }

        public void asyncException(int i, String s, int j) {
            this.logger
                .log(
                    10000,
                    "<- [%1.asyncException] errCode='%2' msg='%3' requestType='%4'",
                    LOGCLASS,
                    String.valueOf(i),
                    String.valueOf(s),
                    String.valueOf(j)
                );
        }

        public void requestBTDeactivation(String s, int i) {
        }

        public void updateTextInputState(final int i, int j) {
            if (!this.isValid(j)) {
                this.logger.log(10000000, "<- [%1.updateTextInputState] Invalid.", LOGCLASS);
            } else {
                this.dispatcher
                    .execute(
                        new AbstractDispatcherRunnable("digitalIpodOutListener.updateTextInputState") {
                            private final int val$state;
                            private final CarplayDSILifecycleController.DSICarplayListenerImpl this$0;

                            {
                                this.this$0 = DSICarplayListenerImpl.this;
                                this.val$state = i;
                            }

                            public void run() {
                                this.this$0
                                    .logger
                                    .log(
                                        1000000,
                                        "<- [%1.updateTextInputState] %2",
                                        "DSICarplayListenerImpl",
                                        this.val$state
                                    );
                                this.this$0.dioDSIControllerListener.updateTextInputState(1 == this.val$state);
                            }
                        }
                    );
            }
        }

        public void updateDeviceInfo(DeviceInfo deviceinfo, int i) {
        }

        public void updateTelephonyState(TelephonyState telephonystate, int i) {
            if (this.isValid(i)) {
                PhoneStateChangedEvent phonestatechangedevent = new PhoneStateChangedEvent(
                    telephonystate.getSignalStrength(),
                    telephonystate.getRegistrationStatus(),
                    telephonystate.isAirplaneMode(),
                    telephonystate.getMobileOperator()
                );
                this.logger.log(1000000, "<- [%1.updateTelephonyState] %2", LOGCLASS, phonestatechangedevent);
                this.eventBus.updatePhoneState(phonestatechangedevent);
            }
        }

        public void updateNowPlayingData(TrackData trackdata, int i) {
            if (this.isValid(i)) {
                TrackDataChangedEvent trackdatachangedevent = new TrackDataChangedEvent.Builder()
                    .setAlbum(trackdata.getAlbum())
                    .setArtist(trackdata.getArtist())
                    .setComposer(trackdata.getComposer())
                    .setDuration(trackdata.getDuration())
                    .setGenre(trackdata.getGenre())
                    .setTitle(trackdata.getTitle())
                    .build();
                this.logger.log(1000000, "<- [%1.updateNowPlayingData] %2", LOGCLASS, trackdatachangedevent);
                SeekHold hold = this.seekHold;
                if (hold != null) {
                    hold.onTrack(trackdata.getTitle(), trackdata.getDuration());
                }
                this.playPositionLogger.trackChanged();
                this.eventBus.updateNowPlayingData(trackdatachangedevent);
                this.notifyPlayPosition(new TrackPlayPositionEvent(0, trackdata.getDuration() / 1000));
            }
        }

        private void notifyPlayPosition(TrackPlayPositionEvent trackplaypositionevent) {
            if (!trackplaypositionevent.equals(this.notifiedPlayPosition)) {
                this.notifiedPlayPosition = trackplaypositionevent;
                this.eventBus.updatePlayPosition(trackplaypositionevent);
            }
        }

        public void updatePlaybackState(PlaybackInfo playbackinfo, int i) {
            if (this.isValid(i)) {
                String app = playbackinfo.getPlaybackApp();
                String normApp = (app != null && app.trim().length() > 0) ? app.trim() : "";
                if (!normApp.equals(this.notifiedPlaybackApp)) {
                    this.notifiedPlaybackApp = normApp;
                    de.audi.app.terminalmode.combi.TerminalModeBapCombi.onCarPlayPlaybackAppChanged(normApp);
                }
                /* Deduplicate PlaybackState just like notifyPlayPosition above.
                 * dio_manager invokes updatePlaybackState on every iAP2 0x5001
                 * PlaybackAttributes update (shuffle/repeat/speed/queue/retry).
                 * Without deduplication, an in-flight status=PLAYING packet arriving
                 * while "audio paused by mute" is still in flight to the iPhone fires
                 * AudibleStateSyncer.onDevicePlayingWhileNotAudible() -> demute(),
                 * unmuting the MMI and causing a Play/Pause bounce at volume=0. */
                PlaybackInfoChangedEvent.PlaybackState state = this.convert(playbackinfo.getStatus());
                if (state == this.notifiedPlaybackState) {
                    return;
                }
                this.notifiedPlaybackState = state;
                Log.i("StartAudio", "phone playback " + state);
                SeekHold hold = this.seekHold;
                if (hold != null) hold.onPlayback(state, state == PlaybackInfoChangedEvent.PlaybackState.PLAYING);
                this.feedAutoPlay(state);
                PlaybackInfoChangedEvent playbackinfochangedevent = new PlaybackInfoChangedEvent.Builder()
                    .setPlaybackState(state)
                    .build();
                this.logger.log(1000000, "<- [%1.updatePlaybackState] %2", LOGCLASS, playbackinfochangedevent);
                this.playPositionLogger.playbackStateChanged();
                this.eventBus.updatePlaybackInfo(playbackinfochangedevent);
            }
        }

        private PlaybackInfoChangedEvent.PlaybackState convert(int i) {
            switch (i) {
                case 0:
                default:
                    return PlaybackInfoChangedEvent.PlaybackState.STOPPED;
                case 1:
                    return PlaybackInfoChangedEvent.PlaybackState.PLAYING;
                case 2:
                    return PlaybackInfoChangedEvent.PlaybackState.PAUSED;
                case 3:
                    return PlaybackInfoChangedEvent.PlaybackState.SEEKFORWARD;
                case 4:
                    return PlaybackInfoChangedEvent.PlaybackState.SEEKBACKWARD;
            }
        }

        public void updatePlayposition(int i, int j) {
            if (this.isValid(j)) {
                SeekHold hold = this.seekHold;
                if (hold != null) hold.onPosition(i);
                this.playPositionLogger.updatePlayPosition(i / 1000, this.notifiedPlayPosition.getTotalTimeOfTrack());
                this.notifyPlayPosition(
                    new TrackPlayPositionEvent(i / 1000, this.notifiedPlayPosition.getTotalTimeOfTrack())
                );
            }
        }

        public void updateCoverArtUrl(ResourceLocator resourcelocator, int i) {
        }

        public void updateCallState(final CallState[] acallstate, int i) {
            if (!this.isValid(i)) {
                this.logger.log(10000000, "<- [%1.updateCallState] Invalid.", LOGCLASS);
            } else {
                this.dispatcher
                    .execute(
                        new AbstractDispatcherRunnable("digitalIpodOutListener.updateCallState") {
                            private final CallState[] val$callState;
                            private final CarplayDSILifecycleController.DSICarplayListenerImpl this$0;

                            {
                                this.this$0 = DSICarplayListenerImpl.this;
                                this.val$callState = acallstate;
                            }

                            public void run() {
                                GatedPhoneService.onCarPlayCalls(this.val$callState);
                                noteCallStateChanged();
                                GList glist = Generics.newArrayListWithCapacity(this.val$callState.length);

                                for (int j = 0; j < this.val$callState.length; j++) {
                                    glist.add(new CallStateChangedEvent(this.val$callState[j]));
                                }

                                this.this$0.logger.log(1000000, "<- [%1.updateCallState]", "DSICarplayListenerImpl");
                                this.this$0.eventBus.updateCallState(glist);
                            }
                        }
                    );
            }
        }

        public void duckAudio(final int i, final double d0) {
            this.dispatcher.execute(new AbstractDispatcherRunnable("digitalIpodOutListener.duckAudio") {
                private final int val$duration;
                private final double val$volume;
                private final CarplayDSILifecycleController.DSICarplayListenerImpl this$0;

                {
                    this.this$0 = DSICarplayListenerImpl.this;
                    this.val$duration = i;
                    this.val$volume = d0;
                }

                public void run() {
                    this.this$0.logger.log(1000000, "<- [%1.duckAudio]", "DSICarplayListenerImpl");
                    this.this$0.dioDSIControllerListener.duckAudio(this.val$duration, this.val$volume);
                }
            });
        }

        public void unduckAudio(final int i) {
            this.dispatcher
                .execute(
                    new AbstractDispatcherRunnable("digitalIpodOutListener.unduckAudio") {
                        private final int val$duration;
                        private final CarplayDSILifecycleController.DSICarplayListenerImpl this$0;

                        {
                            this.this$0 = DSICarplayListenerImpl.this;
                            this.val$duration = i;
                        }

                        public void run() {
                            this.this$0
                                .logger
                                .log(1000000, "<- [%1.unduckAudio] %2", "DSICarplayListenerImpl", this.val$duration);
                            this.this$0.dioDSIControllerListener.unduckAudio(this.val$duration);
                        }
                    }
                );
        }

        public void oemAppSelected() {
            this.dispatcher.execute(new AbstractDispatcherRunnable("digitalIpodOutListener.oemAppSelected") {
                private final CarplayDSILifecycleController.DSICarplayListenerImpl this$0;

                {
                    this.this$0 = DSICarplayListenerImpl.this;
                }

                public void run() {
                    this.this$0.logger.log(1000000, "<- [%1.oemAppSelected]", "DSICarplayListenerImpl");
                    this.this$0.dioDSIControllerListener.oemAppSelected();
                }
            });
        }

        public void updateMainAudioType(final int i, int j) {
            if (!this.isValid(j)) {
                this.logger.log(10000000, "<- [%1.updateMainAudioType] Invalid.", LOGCLASS);
            } else {
                Log.i("StartAudio", "phone MAIN_AUDIO type=" + i);
                mainAudioPhone = i == 1 || i == 3;
                noteMainAudioPhoneOrSpeech(i == 1 || i == 3 || i == 4);
                boolean holdMediaRoute;
                synchronized (this.mainAudioLock) {
                    holdMediaRoute = (i == 0 && this.lastForwardedAudioType == 2);
                    if (!holdMediaRoute) {
                        this.lastForwardedAudioType = i;
                        this.mainAudioRevision++;
                    }
                }
                if (holdMediaRoute) {
                    /* Hold CarPlay's media audio route across track skips and pauses:
                     * iOS keeps mainAudio controller even when tearing down type=103
                     * between tracks or pausing, so forwarding updateMainAudioType(0)
                     * to CarPlayDSIManager would release entertainment connection 162
                     * and fall back to FM Tuner (plus reset BAP active presentation).
                     * Only explicit MMI borrow/take (trackRequestedScreenOwner id=1,
                     * owner=1), Phone/Siri/Ringtone (1/3/4), or session reset clears
                     * lastForwardedAudioType. */
                    this.logger.log(
                        1000000,
                        "<- [%1.updateMainAudioType] 0 (held while CarPlay media active)",
                        LOGCLASS
                    );
                    return;
                }
                this.dispatcher
                    .execute(
                        new AbstractDispatcherRunnable("digitalIpodOutListener.updateMainAudioType") {
                            private final int val$audioType;
                            private final CarplayDSILifecycleController.DSICarplayListenerImpl this$0;

                            {
                                this.this$0 = DSICarplayListenerImpl.this;
                                this.val$audioType = i;
                            }

                            public void run() {
                                noteMainAudioPhoneOrSpeech(this.val$audioType == 1 || this.val$audioType == 3 || this.val$audioType == 4);
                                this.this$0
                                    .logger
                                    .log(
                                        1000000,
                                        "<- [%1.updateMainAudioType] %2",
                                        "DSICarplayListenerImpl",
                                        this.val$audioType
                                    );
                                this.this$0.dioDSIControllerListener.updateMainAudioType(this.val$audioType);
                            }
                        }
                    );
            }
        }

        protected boolean isValid(int i) {
            return 1 == i;
        }
    }

    private class TerminalModeDSIKeyEventsController implements ITerminalModeDSIKeyEventsController {
        private static final String LOGCLASS = "TerminalModeDSIKeyEventsController";
        private final CarplayDSILifecycleController this$0;

        private TerminalModeDSIKeyEventsController(CarplayDSILifecycleController carplaydsilifecyclecontroller) {
            this.this$0 = carplaydsilifecyclecontroller;
        }

        /* Wire TouchpadController's DPAD output back through the stock DSI bridge:
         * - Left / Right use postRotaryEvent(-1 / +1), i.e. 1D linear Wheel focus
         *   movement (identical to rotating the MMI knob).  Using 2D spatial
         *   JS_WEST=5 / JS_EAST=6 nudged focus horizontally out of vertical lists
         *   in Apple Music/Podcasts and scrubbed the Now Playing progress bar
         *   instead of moving between Previous / Play-Pause / Next.
         * - Up / Down use postButtonEvent(JS_NORTH=7 / JS_SOUTH=8; state 0=press,
         *   1=release) for vertical navigation. */
        private void installTouchpadSink() {
            final CarplayDSILifecycleController outer = this.this$0;
            TouchpadController.getInstance().setTouchSink(new TouchpadController.TouchSink() {
                public void postDpad(int keyCode) {
                    try {
                        if (outer.dsiCarplaySafe == null) return;
                        switch (keyCode) {
                            case TouchpadController.KEY_DPAD_LEFT:
                                outer.dsiCarplaySafe.postRotaryEvent(-1);
                                break;
                            case TouchpadController.KEY_DPAD_RIGHT:
                                outer.dsiCarplaySafe.postRotaryEvent(1);
                                break;
                            case TouchpadController.KEY_DPAD_UP:
                                outer.dsiCarplaySafe.postButtonEvent(7, 0);
                                outer.dsiCarplaySafe.postButtonEvent(7, 1);
                                break;
                            case TouchpadController.KEY_DPAD_DOWN:
                                outer.dsiCarplaySafe.postButtonEvent(8, 0);
                                outer.dsiCarplaySafe.postButtonEvent(8, 1);
                                break;
                            default:
                                break;
                        }
                    } catch (Throwable t) { /* never break the DSI flow */ }
                }
            });
            /* Console keys open CarPlay: bridge requestUI to the DSI proxy, then wrap the
             * stock button listeners; the per-key settings decide at each press.  Removed
             * in deinit(). */
            ConsoleKeyCarPlay.setUiRequester(new ConsoleKeyCarPlay.UiRequester() {
                public void open(int ui) {
                    try {
                        if (ui == 0 && outer.carPlayDsiController != null) {
                            outer.carPlayDsiController.submitExplicitUiZero();
                            return;
                        }
                        if (outer.carPlayDsiController != null) outer.carPlayDsiController.cancelPendingUi();
                        /* Targeted non-zero requestUI (e.g. Home=1) does not touch manager+0x244. */
                        if (outer.dsiCarplaySafe != null) outer.dsiCarplaySafe.requestUI(ui);
                    }
                    catch (Throwable t) { /* never break the DSI flow */ }
                }
            });
            /* Preferred path: send the URL itself.  While the MMI is not showing CarPlay the
             * URL is also parked, so the stock requestUI(0) of the mode switch and the screen
             * hand-over repeat it instead of overriding it (same mechanism as the VC dial). */
            ConsoleKeyCarPlay.setUrlRequester(new ConsoleKeyCarPlay.UrlRequester() {
                public void open(String url) {
                    try {
                        if (outer.carPlayDsiController != null) outer.carPlayDsiController.cancelPendingUi();
                        if (outer.dsiCarplaySafe == null) {
                            com.luka.carplay.framework.Log.w("ConsoleKey", "open(" + url + ") skipped: dsiCarplaySafe is null");
                            return;
                        }
                        boolean owned = outer.dsiCarPlayListener.isScreenOwnedByDevice();
                        if (!owned) {
                            outer.dsiCarPlayListener.setPendingTelUrl(url);
                        }
                        if (ConsoleKeyCarPlay.URL_HOME.equals(url)) {
                            /* BUTTON_HOME 2: dio_manager forwards it only while CarPlay owns
                             * the screen; otherwise ask for CarPlay Home (1) to take the screen
                             * and post BUTTON_HOME on the hand-over. */
                            if (owned) {
                                outer.dsiCarplaySafe.postButtonEvent(2, 0);
                                outer.dsiCarplaySafe.postButtonEvent(2, 1);
                            } else {
                                outer.dsiCarplaySafe.requestUI(1);
                            }
                            return;
                        }
                        if (!owned && DSICarplayListenerImpl.isDeferredScreenHandoverUrl(url)) {
                            /* app:<bundle> may be silently ignored by iOS when Enhanced Integration
                             * is off; request CarPlay screen ownership unconditionally first
                             * (requestUI(1) does not touch manager+0x244) and let trackScreenOwner()
                             * dispatch requestUI2(url) once DEVICE owns the screen. */
                            outer.dsiCarplaySafe.requestUI(1);
                            return;
                        }
                        outer.dsiCarplaySafe.requestUI2(url);
                    } catch (Throwable t) {
                        com.luka.carplay.framework.Log.w("ConsoleKey", "open(" + url + ") failed: " + t);
                    }
                }
            });
            ConsoleKeyCarPlay.setScreenChecker(new ConsoleKeyCarPlay.ScreenChecker() {
                public boolean isCarPlayOnScreen() {
                    return outer.dsiCarPlayListener.isScreenOwnedByDevice();
                }
            });
            ConsoleKeyCarPlay.setMusicReturner(new ConsoleKeyCarPlay.MusicReturner() {
                public void returnMusic() {
                    if (outer.carPlayDsiController != null) outer.carPlayDsiController.returnMusic();
                }
            });
            CarPlayWakeResume.setListener(new CarPlayWakeResume.Listener() {
                public void onStandby(boolean standby) {
                    if (outer.carPlayDsiController != null) outer.carPlayDsiController.onStandby(standby);
                }
            });
            ConsoleKeyCarPlay.setScreenResetter(new ConsoleKeyCarPlay.ScreenResetter() {
                public void reset() {
                    outer.dsiCarPlayListener.resetScreenOwnership();
                }
            });
            try { ConsoleKeyCarPlay.install(outer.fw); } catch (Throwable t) { }
        }

        public void updateKey(Key key, KeyState keystate) {
            /* Raw key 40 (left MFW roller) and raw key 16 (centre DDS) both become
             * DDS_SELECT in the stock keyboard stack.  The raw listener marks only
             * key 40, so consume that copy here before it reaches iOS.  This applies
             * on every VC tab: on MAP the press drives cluster route-info; elsewhere
             * it remains a VC-only key.  The centre-console knob is never marked. */
            if (Key.DDS_SELECT.is(key)
                    && SteeringWheelInputModule.consumeCollapsedSelect(keystate)) {
                this.this$0.logger.log(
                    1000000, "[%1.updateKey] suppress MFW DDS_SELECT for CarPlay", LOGCLASS);
                return;
            }

            /* Central-console knob press (DDS_SELECT = Dreh-Drück-Steller):
             * When touch-cursor is visible, pressing the physical knob clicks/drags
             * at the cursor position instead of firing stock knob focus-select.
             * When cursor is hidden, DDS_SELECT falls through to stock CarPlay select.
             * Physical BACK keeps an already-visible cursor awake across CarPlay back
             * navigation; rotary turns and other hard keys immediately hide the cursor. */
            if (Key.DDS_SELECT.is(key)) {
                boolean pressed = keystate.is(KeyState.PRESSED);
                boolean released = keystate.is(KeyState.RELEASED);
                if ((pressed || released)
                        && CursorPad.knobKey(this.this$0.dsiCarplaySafe, pressed)) {
                    return;
                }
            } else if (Key.BACK.is(key)) {
                CursorPad.backKey(this.this$0.dsiCarplaySafe, keystate.is(KeyState.PRESSED));
            } else {
                CursorPad.stockInput(this.this$0.dsiCarplaySafe);
            }
            if (TerminalModeUtils.isJoystickMiddleposition(key)) {
                if (null != this.this$0.lastJoystickkey) {
                    this.this$0
                        .logger
                        .log(
                            1000000,
                            "[%1.updateKey] joystick middle position, release button %2",
                            LOGCLASS,
                            this.this$0.lastJoystickkey
                        );
                    this.this$0.dsiCarplaySafe.postButtonEvent(this.getKeyId(this.this$0.lastJoystickkey), 1);
                    this.this$0.lastJoystickkey = null;
                }
            } else {
                int i = this.getKeyId(key);
                if (0 == i) {
                    this.this$0.logger.log(1000000, "[%1.updateKey] unknown key id", LOGCLASS);
                } else {
                    int j = this.getKeyState(keystate);
                    this.this$0.logger.log(1000000, "[%1.updateKey] %2 %3", LOGCLASS, String.valueOf(i), j);
                    CarPlayAutoPlay.noteUserInput();
                    if (TerminalModeUtils.isJoystick(key)) {
                        this.this$0.lastJoystickkey = key;
                    }

                    this.this$0.dsiCarplaySafe.postButtonEvent(i, j);
                }
            }
        }

        public void updateTouchEvent(int i, int j, int l1, int k, int l, int i1, int j1) {
            this.this$0
                .logger
                .log(
                    1000000,
                    "[%1.updateTouchEvent] c=%2 x=%3 y=%4",
                    LOGCLASS,
                    String.valueOf(j),
                    String.valueOf(k),
                    String.valueOf(l)
                );
            TouchEvent[] atouchevent = new TouchEvent[j];
            if (j >= 1) {
                atouchevent[0] = new TouchEvent(k, l);
            }

            if (j >= 2) {
                int[] aint = this.calcSecondCorr(k, l, i1, j1);
                atouchevent[1] = new TouchEvent(aint[0], aint[1]);
            }

            TouchEvent[] atouchevent1;
            if (null != this.this$0.lastFingers && this.this$0.lastFingers.length > atouchevent.length) {
                atouchevent1 = new TouchEvent[this.this$0.lastFingers.length];

                for (int k1 = 0; k1 < this.this$0.lastFingers.length; k1++) {
                    if (k1 < atouchevent.length - 1) {
                        atouchevent1[k1] = atouchevent[k1];
                    } else {
                        atouchevent1[k1] = this.this$0.lastFingers[k1];
                    }
                }
            } else {
                atouchevent1 = atouchevent;
            }

            if (this.this$0.logger.isDebug()) {
                if (j == 1) {
                    this.this$0
                        .logger
                        .log(
                            1000000,
                            "[%1.updateTouchEvent] %2/%3",
                            LOGCLASS,
                            atouchevent1[0].getX(),
                            atouchevent1[0].getY()
                        );
                } else if (j >= 2) {
                    Buffer buffer = new Buffer(50);
                    buffer.append(atouchevent1[0].getX());
                    buffer.append('/');
                    buffer.append(atouchevent1[0].getY());
                    buffer.append(' ');
                    buffer.append(atouchevent1[1].getX());
                    buffer.append('/');
                    buffer.append(atouchevent1[1].getY());
                    this.this$0.logger.log(1000000, "[%1.updateTouchEvent] %2", LOGCLASS, buffer.toString());
                }
            }

            if (0 != j) {
                this.this$0.lastFingers = atouchevent1;
            } else {
                this.this$0.lastFingers = null;
            }

            CarPlayAutoPlay.noteUserInput();
            this.this$0.dsiCarplaySafe.postTouchEvent(this.getDSITouchInputId(i), j, atouchevent1);
        }

        public void updateTouchEvents(de.audi.app.terminalmode.keyevents.TouchEvent[] atouchevent) {
            /* Touchscreen events follow the stock conversion/sort path on DSI input 1.  MMI
             * touchpad single-finger events become DPAD ticks via TouchpadController: native
             * trackpad focus mode crashes Apple Music on iOS 27.2 (UIKit "pan-gesture-based
             * focus movement without a touchpad"), see docs/reference/ARCHITECTURE.md, "MMI
             * touchpad".  Partition per event, never by element 0, so a mixed batch cannot
             * inject pad coordinates into the touchscreen stream.  Active: getTouchState() != 1. */
            TouchpadController c = TouchpadController.getInstance();
            if (atouchevent == null || atouchevent.length == 0) { c.onTouchEnd(); return; }

            ArrayList screen = new ArrayList(atouchevent.length);
            int screenActive = 0;
            int padCount = 0, padActive = 0, padFirstActive = -1;
            for (int i = 0; i < atouchevent.length; i++) {
                if (atouchevent[i].isTouchScreen()) {
                    screen.add(new TouchEvent(
                        atouchevent[i].getCurrentX() - this.this$0.configuration.getScreenOffsetX(),
                        atouchevent[i].getCurrentY() - this.this$0.configuration.getScreenOffsetY()));
                    if (atouchevent[i].getTouchState() != 1) screenActive++;
                } else {
                    padCount++;
                    if (atouchevent[i].getTouchState() != 1) {
                        if (padActive == 0) padFirstActive = i;
                        padActive++;
                    }
                }
            }
            if (!screen.isEmpty()) {
                CarPlayAutoPlay.noteUserInput();
                Collections.sort(screen, new TouchXComparator());
                this.this$0.dsiCarplaySafe.postTouchEvent(
                    1, screenActive, (TouchEvent[])screen.toArray(new TouchEvent[screen.size()]));
            }
            if (padCount > 0 && padActive == 1) {
                boolean isPressed = atouchevent[padFirstActive].getTouchState()
                    == de.audi.app.terminalmode.keyevents.TouchEvent.TOUCH_STATE_PRESSED;
                if (CarPlaySettingsUi.isTouchpadCursorMode() && CursorPad.isActive()) {
                    if (CursorPad.isProvisional()) {
                        if (isPressed) c.onTouchEnd();
                        c.trackOneFingerSilent(atouchevent[padFirstActive].getCurrentX(),
                            atouchevent[padFirstActive].getCurrentY());
                    } else {
                        c.onTouchEnd();
                    }
                } else {
                    if (isPressed) c.onTouchEnd();
                    c.onOneFinger(atouchevent[padFirstActive].getCurrentX(),
                        atouchevent[padFirstActive].getCurrentY());
                }
            } else {
                c.onTouchEnd();
            }
        }

        /** Stock updateTouchEvents orders fingers left-to-right before DSI serialization. */
        private final class TouchXComparator implements Comparator {
            public int compare(Object a, Object b) {
                return ((TouchEvent)a).getX() - ((TouchEvent)b).getX();
            }
        }

        public void updateRotary(int i) {
            this.this$0.logger.log(1000000, "[%1.updateRotary] %2", LOGCLASS, i);
            /* updateRotary = the CENTRAL console MMI knob → must drive the CarPlay Main UI
             * (next/prev). Cluster altScreen zoom comes from the steering-wheel MapScale BAP
             * callback and is sent as changeMapZoomLevel; it must never use this seam. */
            if (i != 0) CursorPad.stockInput(this.this$0.dsiCarplaySafe);
            this.this$0.dsiCarplaySafe.postRotaryEvent(i);
        }

        private int getKeyState(KeyState keystate) {
            if (keystate.is(KeyState.PRESSED)) {
                return 0;
            }

            if (keystate.is(KeyState.RELEASED)) {
                return 1;
            }

            this.this$0.logger.log(1000000, "[%1.getKeyState] Unsupported key state %2", LOGCLASS, keystate);
            return -1;
        }

        private int getKeyId(Key key) {
            if (Key.BACK.is(key)) {
                return 3;
            }

            if (Key.DDS_SELECT.is(key)) {
                return 1;
            }

            if (key.isOneOf(Key.JS_NORTH, Key.SOFTKEY_SOUTHWEST)) {
                return 7;
            }

            if (key.isOneOf(Key.JS_EAST, Key.SOFTKEY_NORTHEAST)) {
                return 6;
            }

            if (key.isOneOf(Key.JS_SOUTH, Key.SOFTKEY_SOUTHEAST)) {
                return 8;
            }

            if (key.isOneOf(Key.JS_WEST, Key.SOFTKEY_NORTHWEST)) {
                return 5;
            }

            if (key.is(Key.SOFTKEY_EAST)) {
                return 17;
            }

            if (key.is(Key.SOFTKEY_WEST)) {
                return 16;
            }

            this.this$0.logger.log(1000000, "[%1.getKeyId] Unsupport %2", LOGCLASS, key);
            return 0;
        }

        private int getDSITouchInputId(int i) {
            switch (i) {
                case 0:
                case 1:
                default:
                    return 0;
                case 2:
                    return 1;
            }
        }

        private int[] calcSecondCorr(int i, int j, int j1, int k) {
            if (k > 100) {
                k -= 100;
            }

            int l = (int)(i + Math.acos(k / 100) * k);
            int i1 = (int)(j + Math.asin(k / 100) * k);
            return new int[]{l, i1};
        }

        public void updateCharacterEvent(String[] astring, int[] aint) {
            this.this$0.logger.log(1000000, "[%1.updateCharacterEvent]", LOGCLASS);
            this.this$0.dsiCarplaySafe.postCharacterEvent(astring.length, astring);
        }
    }
}
