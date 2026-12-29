package de.audi.app.terminalmode.combi;

import com.luka.carplay.coverart.CoverArt;
import de.audi.app.terminalmode.IContext;
import de.audi.app.terminalmode.ITerminalModeComponent;
import de.audi.app.terminalmode.audio.AudioConnectionState;
import de.audi.app.terminalmode.audio.IAudioStateListener;
import de.audi.app.terminalmode.device.IActiveDeviceStateListener;
import de.audi.app.terminalmode.device.TMDevice;
import de.audi.app.terminalmode.events.DefaultEventListener;
import de.audi.app.terminalmode.events.PlaybackInfoChangedEvent;
import de.audi.app.terminalmode.events.TrackDataChangedEvent;
import de.audi.app.terminalmode.events.TrackPlayPositionEvent;
import de.audi.app.terminalmode.osgi.IServiceManager;
import de.audi.app.terminalmode.osgi.IServiceTracker;
import de.audi.atip.interapp.bap.data.TimeStamp;
import de.audi.atip.interapp.combi.bap.audio.CombiBAPServiceTerminalMode;
import de.audi.atip.interapp.combi.bap.audio.data.CombiBAPAudioSource;
import de.audi.atip.interapp.combi.bap.audio.data.CombiBAPCurrentStationInfo;
import de.audi.atip.interapp.combi.bap.audio.data.PlayPosition;
import de.audi.atip.interapp.def.DefaultServiceTrackerCustomizer;
import de.audi.atip.log.LogChannel;
import org.osgi.framework.BundleContext;
import org.osgi.framework.ServiceReference;

public class TerminalModeBapCombi implements ITerminalModeComponent {
    private static final String LOGCLASS = "TerminalModeBapCombi";
    private final IContext context;
    private final BundleContext bundleContext;
    private final LogChannel lc;
    private final IServiceTracker serviceTracker;
    private final IServiceManager serviceManager;
    private final TerminalModeBapCombi.EventListener eventListener;
    private final TerminalModeBapCombi.CachingEventListener cachingEventListener;
    private volatile CombiBAPServiceTerminalMode bapService;
    private TerminalModeBapCombi.ActiveDeviceStateListener activeDeviceListener;
    private final IAudioStateListener audioStateListener;
    private volatile int activeBapSourceType;
    private CombiBAPServiceTerminalMode activeSourceSentService;
    private int activeSourceSentType;
    private String activeSourceSentName = "";
    private boolean activeSourceSentActive;
    private volatile boolean audioFocusActive;
    private static volatile TerminalModeBapCombi activeInstance;
    private static volatile String latestCarPlayPlaybackApp = "";

    public TerminalModeBapCombi(IContext icontext) {
        this.context = icontext;
        this.bundleContext = this.context.getFramework().getBundleCxt();
        this.lc = this.context.getLogger().main();
        this.bapService = new NullCombiBAPService(this.lc);
        this.serviceManager = this.context.getServiceManager();
        this.serviceTracker = this.serviceManager
            .createServiceTracker(
                CombiBAPServiceTerminalMode.class,
                new TerminalModeBapCombi.CombiBapServiceTrackerCustomizer(this)
            );
        this.eventListener = new TerminalModeBapCombi.EventListener(this);
        this.cachingEventListener = new TerminalModeBapCombi.CachingEventListener(this);
        this.activeDeviceListener = new TerminalModeBapCombi.ActiveDeviceStateListener(this);
        this.audioStateListener = new TerminalModeBapCombi.AudioStateListener(this);
    }

    public void init() {
        activeInstance = this;
        this.serviceTracker.open();
        this.context.getEventBus().registerListener(this.cachingEventListener);
        this.context.getDeviceManager().addActiveDeviceListener(this.activeDeviceListener);
        this.context.getAudioManager().addAudioContextListener(this.audioStateListener);

        /* ===== CarPlay: bring the transport (bus :19810) up ALWAYS-ON at component
         * init, independent of any CarPlay session — the C hook connects once at boot
         * and stays connected.  onActivate/onDeactivate only gate the modules. ===== */
        try {
            com.luka.carplay.core.CarPlayApp.startTransport(this.context);
        } catch (Throwable t) { /* never crash the stock component init */ }
        try { com.luka.carplay.coverart.CoverArt.getInstance().start(this.eventListener); }
        catch (Throwable t) { /* optional */ }
    }

    public void deinit() {
        if (activeInstance == this) {
            activeInstance = null;
        }
        this.clearClusterIfOwned("deinit");
        this.eventListener.suspendPresentation();
        try { com.luka.carplay.applinks.CarPlayPresetHandler.shutdown(); }
        catch (Throwable t) { /* optional lifecycle cleanup */ }
        try { com.luka.carplay.core.CarPlayApp.onDeactivateAndWait(); }
        catch (Throwable t) { /* optional lifecycle cleanup */ }
        try { com.luka.carplay.coverart.CoverArt.getInstance().stop(this.eventListener); }
        catch (Throwable t) { /* optional */ }
        this.serviceTracker.close();
        this.context.getEventBus().unregisterListener(this.eventListener);
        this.context.getEventBus().unregisterListener(this.cachingEventListener);
        this.context.getDeviceManager().removeActiveDeviceListener(this.activeDeviceListener);
        this.context.getAudioManager().removeAudioContextListener(this.audioStateListener);
        this.clearActiveSourceTracking();
    }

    public static void onCarPlayPlaybackAppChanged(String playbackApp) {
        String name = playbackApp == null ? "" : playbackApp.trim();
        latestCarPlayPlaybackApp = name;
        TerminalModeBapCombi inst = activeInstance;
        if (inst != null) {
            inst.handleCarPlayPlaybackAppChanged(name);
        }
    }

    private void handleCarPlayPlaybackAppChanged(String playbackApp) {
        int activeType = this.activeBapSourceType;
        if (activeType == 37 && com.luka.carplay.core.CarPlayApp.isActive()) {
            this.ensureActiveSourceSent(activeType, false, "playbackApp");
        }
    }

    private String resolveSourceName(int sourceType) {
        if (sourceType == 37) {
            String app = latestCarPlayPlaybackApp;
            return (app != null && app.length() > 0) ? app : "Apple CarPlay";
        }
        if (sourceType == 39) return "Android Auto";
        return "MirrorLink";
    }

    private synchronized boolean ensureActiveSourceSent(int sourceType, boolean force, String reason) {
        if (sourceType <= 0) return false;
        this.activeBapSourceType = sourceType;
        CombiBAPServiceTerminalMode svc = this.bapService;
        if (svc == null) return false;
        boolean realService = !(svc instanceof NullCombiBAPService);
        String sourceName = resolveSourceName(sourceType);
        /* Avoid stealing VC ActiveSource from FM Radio / Media on background playbackApp updates. */
        boolean wantActiveSource = !"playbackApp".equals(reason) || this.audioFocusActive;
        boolean sameListSent = realService
            && this.activeSourceSentService == svc
            && this.activeSourceSentType == sourceType
            && sourceName.equals(this.activeSourceSentName);
        if (!force && sameListSent && (!wantActiveSource || this.activeSourceSentActive)) {
            return false;
        }
        CombiBAPAudioSource listSource = new CombiBAPAudioSource(sourceType, 0, 0, 0, sourceName);
        svc.updateSourceListTerminalMode(
            new int[] { sourceType },
            new CombiBAPAudioSource[][] { new CombiBAPAudioSource[] { listSource } });
        if (wantActiveSource) {
            svc.updateActiveSource(sourceType, 0, 0, false, false, 0);
        }
        if (realService) {
            boolean wasActiveForSame = (this.activeSourceSentService == svc
                && this.activeSourceSentType == sourceType
                && this.activeSourceSentActive);
            this.activeSourceSentService = svc;
            this.activeSourceSentType = sourceType;
            this.activeSourceSentName = sourceName;
            this.activeSourceSentActive = wantActiveSource || wasActiveForSame;
            com.luka.carplay.framework.Log.i("CoverArt",
                "BAP ensureActiveSource: type=" + sourceType + " name=" + sourceName
                + " reason=" + reason + (wantActiveSource ? "" : " (list-only)"));
            return true;
        }
        return false;
    }

    /* Stock hands entertainment focus to the tuner when a phone leaves, and the tuner then
     * overwrites the station on the VC. This patch keeps the focus with CarPlay (across a
     * drop, and silently from boot until the phone connects), so nothing overwrites the
     * last track: it stayed on the cluster after a restart or sleep. Blank it ourselves,
     * but only while TerminalMode owns the focus; otherwise the station on the VC belongs
     * to the source that took over. */
    private void clearClusterIfOwned(String reason) {
        if (!this.audioFocusActive) return;
        try { this.eventListener.clearCluster(reason); }
        catch (Throwable t) { /* never crash the stock flow */ }
    }

    private synchronized void clearActiveSourceSentOnly() {
        this.activeSourceSentService = null;
        this.activeSourceSentType = 0;
        this.activeSourceSentName = "";
        this.activeSourceSentActive = false;
    }

    private synchronized void clearActiveSourceTracking() {
        this.activeBapSourceType = 0;
        this.activeSourceSentService = null;
        this.activeSourceSentType = 0;
        this.activeSourceSentName = "";
        this.activeSourceSentActive = false;
        latestCarPlayPlaybackApp = "";
    }

    private final class ActiveDeviceStateListener implements IActiveDeviceStateListener {
        private final TerminalModeBapCombi this$0;
        private Object activeCarPlayDeviceId;
        private Object lastCarPlayDeviceId;

        private ActiveDeviceStateListener(TerminalModeBapCombi terminalmodebapcombi) {
            this.this$0 = terminalmodebapcombi;
        }

        public void updateActiveDeviceState(TMDevice tmdevice) {
            if (tmdevice.connectionState().is(TMDevice.ConnectionState.ACTIVATING)) {
                this.this$0.bapService.updateActiveInfoState(9);
                int i = this.getBapSourceType(tmdevice);
                this.this$0.ensureActiveSourceSent(i, true, "ACTIVATING");
                this.this$0.bapService.updateCurrentStation(new CombiBAPCurrentStationInfo());
                this.this$0
                    .bapService
                    .updatePlayPosition(
                        PlayPosition.builder()
                            .setTimePosition(TimeStamp.getInstanceFromSeconds(65535))
                            .setTotalPlayTime(TimeStamp.getInstanceFromSeconds(65535))
                            .build()
                    );
                this.this$0.bapService.updateActiveInfoState(9);

                /* ===== CarPlay hook: device activating ===== */
                if (tmdevice.isCarplayDevice()) {
                    try {
                        Object devId = tmdevice.getUniqueID();
                        boolean sameActive = com.luka.carplay.core.CarPlayApp.isActive()
                            && this.activeCarPlayDeviceId != null
                            && this.activeCarPlayDeviceId.equals(devId);
                        boolean phoneChanged = this.lastCarPlayDeviceId != null
                            && !this.lastCarPlayDeviceId.equals(devId);
                        String devAddr = tmdevice.getUniqueID().address;
                        boolean wireless = com.luka.carplay.core.TransportDevicePolicy
                            .isWirelessAddress(devAddr);
                        if (!sameActive) {
                            com.luka.carplay.coverart.CoverArt.getInstance().resetSession();
                            this.this$0.cachingEventListener.clearCachedEvents();
                            this.this$0.eventListener.resetCoverMerge();
                        }
                        if (phoneChanged) {
                            com.luka.carplay.telephony.GatedPhoneService.resetSession();
                        }
                        this.activeCarPlayDeviceId = devId;
                        this.lastCarPlayDeviceId = devId;
                        com.luka.carplay.core.CarPlayApp.onActivate(
                            this.this$0.context, devId, devAddr, wireless, false);
                    } catch (Throwable t) { /* never crash the stock flow */ }
                }
            }

            /* ACTIVE arrives both after ACTIVATING (marking the session established for
             * CarPlayBtProfileGuard) and directly when wireless CarPlay activates via SI,
             * after a transient INVALID bounce, or on CarPlay-to-CarPlay handover.
             * When ACTIVATING was skipped, stock never called updateActiveSource(37, ...),
             * leaving BAP ActiveSource at NO_SOURCE (0 / Disc) so VC shows the wrong layout,
             * no progress bar, and rejects CarPlay cover art. Ensure ActiveSource is set now. */
            if (tmdevice.connectionState().is(TMDevice.ConnectionState.ACTIVE)) {
                int sourceType = this.getBapSourceType(tmdevice);
                if (tmdevice.isCarplayDevice()) {
                    try {
                        Object devId = tmdevice.getUniqueID();
                        boolean switched = this.activeCarPlayDeviceId != null
                            && !this.activeCarPlayDeviceId.equals(devId);
                        boolean phoneChanged = this.lastCarPlayDeviceId != null
                            && !this.lastCarPlayDeviceId.equals(devId);
                        String devAddr = tmdevice.getUniqueID().address;
                        boolean wireless = com.luka.carplay.core.TransportDevicePolicy
                            .isWirelessAddress(devAddr);
                        if (!com.luka.carplay.core.CarPlayApp.isActive() || switched) {
                            com.luka.carplay.coverart.CoverArt.getInstance().resetSession();
                            this.this$0.cachingEventListener.clearCachedEvents();
                            this.this$0.eventListener.resetCoverMerge();
                        }
                        if (phoneChanged) {
                            com.luka.carplay.telephony.GatedPhoneService.resetSession();
                        }
                        this.activeCarPlayDeviceId = devId;
                        this.lastCarPlayDeviceId = devId;
                        com.luka.carplay.core.CarPlayApp.onActivate(
                            this.this$0.context, devId, devAddr, wireless, true);
                    } catch (Throwable t) { /* never crash the stock flow */ }
                }
                if (this.this$0.ensureActiveSourceSent(sourceType, false, "ACTIVE")
                        && this.this$0.audioFocusActive) {
                    this.this$0.cachingEventListener.sendCachedEvents();
                }
            }

            /* ===== CarPlay hook: device disconnected =====
             * The REAL disconnect state (from the TMDev diagnostic log) is INVALID with carplay=false —
             * NOT NOT_ATTACHED — because a detached device loses its CarPlay identity.  Matching a specific
             * ConnectionState name is therefore fragile; instead deactivate whenever the device is no longer
             * a CarPlay device while we still think CarPlay is active.  All connect states (ATTACHED /
             * ACTIVATING / ACTIVE) report carplay=true, so this only fires on a genuine drop.  onDeactivate()
             * is idempotent (no-op unless active), so it is safe.  It also releases the cluster pin
             * (AltScreenModule.isConnected()), so the stock map and the View button work again. */
            if (!tmdevice.isCarplayDevice() && (com.luka.carplay.core.CarPlayApp.isActive()
                    || com.luka.carplay.core.CarPlayApp.isAndroidAutoActive()
                        && this.activeCarPlayDeviceId != null)) {
                try {
                    this.activeCarPlayDeviceId = null;
                    this.this$0.clearActiveSourceTracking();
                    com.luka.carplay.core.CarPlayApp.onDeactivate();
                    com.luka.carplay.coverart.CoverArt.getInstance().resetSession();
                    this.this$0.cachingEventListener.clearCachedEvents();
                    this.this$0.eventListener.resetCoverMerge();
                    this.this$0.clearClusterIfOwned("disconnect");
                } catch (Throwable t) { /* never crash the stock flow */ }
            } else if (tmdevice.connectionState().is(TMDevice.ConnectionState.INVALID)
                    || tmdevice.connectionState().is(TMDevice.ConnectionState.NOT_ATTACHED)) {
                this.this$0.clearActiveSourceTracking();
                if (!com.luka.carplay.core.CarPlayApp.isActive()) {
                    /* Reached without the branch above when the session was already
                     * deactivated: a cached track must not be replayed on the next focus gain. */
                    this.this$0.cachingEventListener.clearCachedEvents();
                    this.this$0.clearClusterIfOwned("detached");
                }
            }
        }

        private int getBapSourceType(TMDevice tmdevice) {
            if (tmdevice.isCarplayDevice()) {
                return 37;
            } else {
                return tmdevice.isAndroidAutoDevice() ? 39 : 40;
            }
        }
    }

    private final class AudioStateListener implements IAudioStateListener {
        private final TerminalModeBapCombi this$0;

        private AudioStateListener(TerminalModeBapCombi terminalmodebapcombi) {
            this.this$0 = terminalmodebapcombi;
        }

        public void audioStateChanged(AudioConnectionState audioconnectionstate) {
        }

        public void audioFocusChanged(boolean flag) {
            this.this$0.lc.log(10000000, "[%1.audioFocusChanged] %2", "TerminalModeBapCombi", new Boolean(flag));
            this.this$0.audioFocusActive = flag;
            com.luka.carplay.framework.Log.i("CoverArt", "TerminalMode audioFocusChanged=" + flag);
            if (flag) {
                this.this$0.eventListener.resumePresentation();
                this.this$0.context.getEventBus().registerListener(this.this$0.eventListener);
                int activeType = this.this$0.activeBapSourceType;
                if (activeType > 0) {
                    this.this$0.ensureActiveSourceSent(activeType, false, "audioFocus");
                } else if (!com.luka.carplay.core.CarPlayApp.isActive()) {
                    /* Boot hold: focus is ours, the phone is not here yet. */
                    this.this$0.clearClusterIfOwned("focus without session");
                }
                this.this$0.cachingEventListener.sendCachedEvents();
            } else {
                this.this$0.eventListener.suspendPresentation();
                this.this$0.context.getEventBus().unregisterListener(this.this$0.eventListener);
            }
        }
    }

    private class CachingEventListener extends DefaultEventListener {
        private final TrackPlayPositionEvent INVALID_TIME;
        private final TrackDataChangedEvent INVALID_TRACK;
        private TrackPlayPositionEvent lastPlayPositionEvent;
        private TrackDataChangedEvent lastTrackData;
        private PlaybackInfoChangedEvent lastPlaybackInfo;
        private final TerminalModeBapCombi this$0;

        private CachingEventListener(TerminalModeBapCombi terminalmodebapcombi) {
            this.this$0 = terminalmodebapcombi;
            this.INVALID_TIME = new TrackPlayPositionEvent(-1, 0);
            this.INVALID_TRACK = new TrackDataChangedEvent.Builder().build();
            this.lastPlayPositionEvent = this.INVALID_TIME;
            this.lastTrackData = this.INVALID_TRACK;
        }

        public void updateNowPlayingData(TrackDataChangedEvent trackdatachangedevent) {
            this.lastTrackData = trackdatachangedevent;
        }

        public void updatePlayPosition(TrackPlayPositionEvent trackplaypositionevent) {
            this.lastPlayPositionEvent = trackplaypositionevent;
        }

        public void updatePlaybackInfo(PlaybackInfoChangedEvent playbackinfochangedevent) {
            this.lastPlaybackInfo = playbackinfochangedevent;
        }

        public void sendCachedEvents() {
            if (!this.INVALID_TIME.equals(this.lastPlayPositionEvent)) {
                this.this$0.eventListener.updatePlayPosition(this.lastPlayPositionEvent);
            }

            if (!this.INVALID_TRACK.equals(this.lastTrackData)) {
                this.this$0.eventListener.updateNowPlayingData(this.lastTrackData);
            }

            if (this.lastPlaybackInfo != null) {
                this.this$0.eventListener.updatePlaybackInfo(this.lastPlaybackInfo);
            }
        }

        public void clearCachedEvents() {
            this.lastPlayPositionEvent = this.INVALID_TIME;
            this.lastTrackData = this.INVALID_TRACK;
            this.lastPlaybackInfo = null;
        }
    }

    private final class CombiBapServiceTrackerCustomizer extends DefaultServiceTrackerCustomizer {
        private final TerminalModeBapCombi this$0;

        private CombiBapServiceTrackerCustomizer(TerminalModeBapCombi terminalmodebapcombi) {
            this.this$0 = terminalmodebapcombi;
        }

        public Object addingService(ServiceReference servicereference) {
            CombiBAPServiceTerminalMode combibapserviceterminalmode = (CombiBAPServiceTerminalMode)this.this$0
                .context
                .getServiceManager()
                .getService(servicereference);
            if (combibapserviceterminalmode != null) {
                this.this$0.lc.log(1000000, "[TerminalModeCombi.addingService] %1", combibapserviceterminalmode);
                this.this$0.bapService = combibapserviceterminalmode;
                int activeType = this.this$0.activeBapSourceType;
                if (activeType > 0) {
                    this.this$0.ensureActiveSourceSent(activeType, false, "addingService");
                    if (this.this$0.audioFocusActive) {
                        this.this$0.cachingEventListener.sendCachedEvents();
                    }
                } else if (!com.luka.carplay.core.CarPlayApp.isActive()) {
                    this.this$0.clearClusterIfOwned("service without session");
                }
            }

            return combibapserviceterminalmode;
        }

        public void removedService(ServiceReference servicereference, Object object) {
            this.this$0.lc.log(1000000, "[TerminalModeCombi.removedService] %1", object);
            this.this$0.clearActiveSourceSentOnly();
            this.this$0.bapService = new NullCombiBAPService(this.this$0.lc);
            this.this$0.bundleContext.ungetService(servicereference);
        }
    }

    private class EventListener extends DefaultEventListener implements com.luka.carplay.coverart.CoverArt.Callback {
        private final TerminalModeBapCombi this$0;

        /* CarPlay cover-art: last track (to re-send when late artwork arrives). */
        private String currentTitle = "";
        private String currentArtist = "";
        private String currentAlbum = "";
        private boolean suspended;
        private boolean sentWithoutCover = false;
        private int lastCoverId, lastPictureId;
        /* Observed live: real artwork follows the iOS placeholder after 0.5 to 0.7 s. */
        private static final long COVER_HOLD_MS = 1500L;
        /* YouTube Music / iOS 27 emits transient empty TrackData during track skips while
         * buffering the next stream.  Hold previous VC track text + artwork for 2.5 s so
         * the cluster never flashes "Unknown", while still clearing on genuine stops. */
        private static final long EMPTY_TRACK_CLEAR_DELAY_MS = 2500L;
        private String shownPath;       /* picture last sent to the VC, null for none */
        private boolean holding;
        private int holdSequence;
        private boolean emptyClearHolding;
        private int emptyClearSequence;
        private boolean metadataFromCarPlay = false;
        private int lastLoggedTotalTime = -1;
        private boolean loggedPositivePlayPos = false;
        private int lastLoggedCoverId = 0;
        private boolean lastLoggedMismatch = false;
        private boolean clusterBlank;   /* the VC already shows an empty station */
        private int lastSourceStateInfo = -1;

        private EventListener(TerminalModeBapCombi terminalmodebapcombi) {
            this.this$0 = terminalmodebapcombi;
        }

        /* Bus callbacks run on CarplayBus's reader. Marshal the BAP mutation to TerminalMode's
         * stock dispatcher and re-check the source after the handoff. */
        public void onNewCoverArt(final String path, final int artId) {
            try {
                this.this$0.context.getDispatcher().execute(new Runnable() {
                    public void run() { refreshArtwork(); }
                });
            } catch (Throwable t) { /* component is shutting down */ }
        }

        private synchronized void refreshArtwork() {
            if (suspended || !metadataFromCarPlay ||
                    !com.luka.carplay.core.CarPlayApp.isActive()) {
                com.luka.carplay.framework.Log.i("CoverArt", "BAP refresh skipped: suspended="
                    + suspended + " metaCP=" + metadataFromCarPlay
                    + " active=" + com.luka.carplay.core.CarPlayApp.isActive());
                return;
            }
            if (emptyClearHolding) {
                /* Wait for either the next track or the empty-track debounce timeout so
                 * artwork is not dropped earlier than the held track metadata. */
                CoverArt art = CoverArt.getInstance();
                boolean hasArt;
                synchronized (art) {
                    hasArt = art.matches(currentTitle, currentArtist) && art.getPath() != null;
                }
                if (!hasArt) {
                    return;
                }
            }
            if (currentTitle.length() + currentArtist.length() + currentAlbum.length() > 0)
                publish(true);
            else
                com.luka.carplay.framework.Log.i("CoverArt", "BAP refresh deferred: empty track text");
        }

        /* Resolve the artwork owned by the current track. A track change, an explicit clear or
         * the iOS placeholder would each replace the picture on the VC with the default one for
         * the fraction of a second until the real artwork arrives. Keep the presentation for at
         * most COVER_HOLD_MS instead; real artwork ends the hold at once. */
        private void publish(boolean artworkUpdate, boolean mayHold) {
            CoverArt art = CoverArt.getInstance();
            String path = null;
            int coverId = 0;
            boolean provisional = false;
            synchronized (art) {
                if (metadataFromCarPlay && art.matches(currentTitle, currentArtist)) {
                    path = art.getPath();
                    coverId = art.getArtId();
                    provisional = art.isProvisional();
                    lastLoggedMismatch = false;
                } else if (metadataFromCarPlay && art.hasCoverArt() && !lastLoggedMismatch) {
                    lastLoggedMismatch = true;
                    com.luka.carplay.framework.Log.w("CoverArt",
                        "BAP cover mismatch: titleLen=" + currentTitle.length()
                        + " artistLen=" + currentArtist.length()
                        + " artId=" + art.getArtId());
                }
            }
            boolean differs = path == null ? shownPath != null
                    : shownPath == null || coverId != lastCoverId || !path.equals(shownPath);
            if (mayHold && metadataFromCarPlay && differs && (path == null || provisional)) {
                if (!holding) startHold();
                if (holding) {
                    if (artworkUpdate) return;
                    sentWithoutCover = shownPath == null;
                    sendNowPlaying(currentTitle, currentArtist, currentAlbum, shownPath, lastPictureId);
                    return;
                }
            }
            cancelHold();
            if (!mayHold && metadataFromCarPlay && path == null && currentTitle.length() > 0) {
                com.luka.carplay.framework.Log.w("CoverArt",
                    "BAP cover missing after hold: titleLen=" + currentTitle.length()
                    + " artistLen=" + currentArtist.length()
                    + " artHas=" + art.hasCoverArt()
                    + " artProvisional=" + art.isProvisional()
                    + " artId=" + art.getArtId());
            }
            if (artworkUpdate && !differs) return;
            int id = 0;
            if (path != null) {
                if (coverId != lastCoverId) {
                    lastCoverId = coverId;
                    lastPictureId = artworkUpdate && sentWithoutCover && coverId != -1 ? coverId + 1 : coverId;
                }
                id = lastPictureId;
            } else {
                if (artworkUpdate && sentWithoutCover) return;
                lastCoverId = lastPictureId = 0;
            }
            sentWithoutCover = metadataFromCarPlay && path == null;
            shownPath = path != null && path.length() > 0 && id != 0 ? path : null;
            sendNowPlaying(currentTitle, currentArtist, currentAlbum, path, id);
        }

        private void publish(boolean artworkUpdate) {
            publish(artworkUpdate, true);
        }

        /* Without a delayed dispatcher there is no hold: the change applies immediately. */
        private void startHold() {
            final int sequence = ++holdSequence;
            try {
                this.this$0.context.getDispatcher().execute(new Runnable() {
                    public void run() { holdExpired(sequence); }
                }, COVER_HOLD_MS);
                holding = true;
            } catch (Throwable t) { /* component is shutting down */ }
        }

        private void cancelHold() {
            holding = false;
            ++holdSequence;
        }

        private synchronized void holdExpired(int sequence) {
            if (!holding || sequence != holdSequence) return;
            holding = false;
            if (suspended || emptyClearHolding || !metadataFromCarPlay ||
                    !com.luka.carplay.core.CarPlayApp.isActive()) return;
            publish(true, false);
        }

        private boolean isEmptyTrack(String title, String artist, String album) {
            return title.length() == 0 && artist.length() == 0 && album.length() == 0;
        }

        private boolean startEmptyClear() {
            if (emptyClearHolding) return true;
            if (this.this$0.context == null || this.this$0.context.getDispatcher() == null) {
                return false;
            }
            final int sequence = ++emptyClearSequence;
            try {
                this.this$0.context.getDispatcher().execute(new Runnable() {
                    public void run() { emptyClearExpired(sequence); }
                }, EMPTY_TRACK_CLEAR_DELAY_MS);
                emptyClearHolding = true;
                return true;
            } catch (Throwable t) {
                return false;
            }
        }

        private void cancelEmptyClear() {
            emptyClearHolding = false;
            ++emptyClearSequence;
        }

        private synchronized void emptyClearExpired(int sequence) {
            if (!emptyClearHolding || sequence != emptyClearSequence) return;
            emptyClearHolding = false;
            if (suspended) return;
            cancelHold();
            currentTitle = "";
            currentArtist = "";
            currentAlbum = "";
            metadataFromCarPlay = com.luka.carplay.core.CarPlayApp.isActive();
            publish(false, false);
        }

        public synchronized void updateNowPlayingData(TrackDataChangedEvent event) {
            if (suspended) return;
            String title = event.getTitle() == null ? "" : event.getTitle();
            String artist = event.getArtist() == null ? "" : event.getArtist();
            String album = event.getAlbum() == null ? "" : event.getAlbum();
            boolean carplayActive = com.luka.carplay.core.CarPlayApp.isActive();
            if (isEmptyTrack(title, artist, album)) {
                if (metadataFromCarPlay && carplayActive
                        && !isEmptyTrack(currentTitle, currentArtist, currentAlbum)
                        && startEmptyClear()) {
                    return;
                }
                cancelEmptyClear();
                cancelHold();
                currentTitle = "";
                currentArtist = "";
                currentAlbum = "";
                metadataFromCarPlay = carplayActive;
                publish(false, false);
                return;
            }
            cancelEmptyClear();
            currentTitle = title;
            currentArtist = artist;
            currentAlbum = album;
            metadataFromCarPlay = carplayActive;
            publish(false);
        }

        /* Blank the station on the VC once; real metadata re-arms it. Works while suspended. */
        private synchronized void clearCluster(String reason) {
            resetCoverMerge();
            if (clusterBlank) return;
            com.luka.carplay.framework.Log.i("CoverArt", "BAP clear now playing: " + reason);
            sendNowPlaying("", "", "", null, 0);
            lastSourceStateInfo = 0;
            this.this$0.bapService.updateActiveSourceState(0, 0);
            this.this$0.bapService.updatePlayPosition(
                PlayPosition.builder()
                    .setTimePosition(TimeStamp.getInstanceFromSeconds(65535))
                    .setTotalPlayTime(TimeStamp.getInstanceFromSeconds(65535))
                    .build());
        }

        private synchronized void suspendPresentation() {
            suspended = true;
            resetCoverMerge();
        }

        private synchronized void resumePresentation() {
            suspended = false;
        }

        /** Never merge a new session's artwork with metadata cached for the previous CP/AA source. */
        private synchronized void resetCoverMerge() {
            lastCoverId = lastPictureId = 0;
            shownPath = null;
            cancelEmptyClear();
            cancelHold();
            currentTitle = "";
            currentArtist = "";
            currentAlbum = "";
            sentWithoutCover = false;
            metadataFromCarPlay = false;
            lastLoggedTotalTime = -1;
            loggedPositivePlayPos = false;
            lastLoggedCoverId = 0;
            lastLoggedMismatch = false;
            lastSourceStateInfo = -1;
        }

        public synchronized void updatePlaybackInfo(PlaybackInfoChangedEvent event) {
            if (suspended || event == null) return;
            PlaybackInfoChangedEvent.PlaybackState state = event.getState();
            int stateInfo = 0;
            int stateScope = 0;
            if (state == PlaybackInfoChangedEvent.PlaybackState.SEEKFORWARD
                    || state == PlaybackInfoChangedEvent.PlaybackState.SEEKBACKWARD) {
                stateInfo = 6; /* SourceState_Status.STATE_INFO_SEEK */
                stateScope = 1; /* SourceState_Status.STATE_INFO_SCOPE_FILE_TRACK */
            }
            if (stateInfo != lastSourceStateInfo) {
                lastSourceStateInfo = stateInfo;
                this.this$0.bapService.updateActiveSourceState(stateInfo, stateScope);
            }
        }

        /* Stock now-playing send + optional CarPlay cover-art picture. */
        private void sendNowPlaying(String title, String artist, String album, String coverPath, int coverId) {
            int i = title.length() > 0 ? 6 : 0;
            int j = artist.length() > 0 ? 73 : 0;
            int k = album.length() > 0 ? 74 : 0;
            CombiBAPCurrentStationInfo combibapcurrentstationinfo = new CombiBAPCurrentStationInfo();
            combibapcurrentstationinfo.setPrimaryInformation(title, i, 0);
            combibapcurrentstationinfo.setSecondaryInformation(artist, j);
            combibapcurrentstationinfo.setTertiaryInformation(album, k);
            combibapcurrentstationinfo.setListRef(0);                 /* VC rejects non-zero listRef */
            combibapcurrentstationinfo.setListAbsolutePosition(0);
            int sentCoverId = 0;
            if (coverPath != null && coverPath.length() > 0 && coverId != 0) {
                combibapcurrentstationinfo.setPicture(coverId, coverPath);
                sentCoverId = coverId;
            }
            clusterBlank = sentCoverId == 0 && i == 0 && j == 0 && k == 0
                && !(this.this$0.bapService instanceof NullCombiBAPService);
            if (sentCoverId != lastLoggedCoverId) {
                lastLoggedCoverId = sentCoverId;
                com.luka.carplay.framework.Log.i("CoverArt",
                    "BAP sendNowPlaying: coverId=" + sentCoverId
                    + " titleLen=" + title.length() + " artistLen=" + artist.length());
            }
            this.this$0.lc.log(1000000, "[TerminalModeCombi.updateNowPlayingData] STATES_NO_ERROR!");
            this.this$0.bapService.updateCurrentStation(combibapcurrentstationinfo);
            this.this$0.bapService.updateActiveInfoState(0);
        }

        public void updatePlayPosition(TrackPlayPositionEvent trackplaypositionevent) {
            int total = trackplaypositionevent.getTotalTimeOfTrack();
            int pos = trackplaypositionevent.getPlayTime();
            if (total != lastLoggedTotalTime || (pos > 0 && !loggedPositivePlayPos)) {
                if (total != lastLoggedTotalTime) {
                    lastLoggedTotalTime = total;
                    loggedPositivePlayPos = false;
                }
                if (pos > 0) loggedPositivePlayPos = true;
                com.luka.carplay.framework.Log.i("CoverArt",
                    "BAP playPosition total=" + total + "s pos=" + pos + "s");
            }
            /* VC AsgAudioTimeController marks kDpidMediaTimeValid only when both
             * elapsed and total are <= 0x8ACE (35534 s); clamp invalid/negative
             * or over-range values to 65535 (unknown) instead of letting VC
             * blank the timer. */
            if (total <= 0 || pos < 0 || total > 35534 || pos > 35534) {
                this.this$0
                    .bapService
                    .updatePlayPosition(
                        PlayPosition.builder()
                            .setTimePosition(TimeStamp.getInstanceFromSeconds(65535))
                            .setTotalPlayTime(TimeStamp.getInstanceFromSeconds(65535))
                            .build()
                    );
            } else {
                this.this$0
                    .bapService
                    .updatePlayPosition(
                        PlayPosition.builder()
                            .setTimePosition(TimeStamp.getInstanceFromSeconds(pos))
                            .setTotalPlayTime(
                                TimeStamp.getInstanceFromSeconds(total)
                            )
                            .build()
                    );
            }
        }
    }
}
