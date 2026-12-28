/*
 * CarPlay Route Guidance - BAP Bridge
 *
 * Translates route guidance state to BAP protocol calls via AppConnectorNavi,
 * and drives maneuver_render via TCP for LVDS video rendering.
 *
 * BAP path: ManeuverDescriptor, distance, street, lane guidance, ETA -> VC/HUD navigation data.
 * maneuver_render path: CMD_MANEUVER over TCP -> maneuver_render EGL/GLES2 -> video encoder -> MOST -> VC LVDS.
 *
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.rgd;

import com.luka.carplay.core.CarPlayApp;
import com.luka.carplay.framework.Log;
import com.luka.carplay.framework.HuTime;
import de.audi.atip.base.IFrameworkAccess;
import de.audi.atip.interapp.combi.bap.navi.CombiBAPServiceNavi;
import de.audi.atip.interapp.combi.bap.navi.data.CombiBAPDestinationInfo;
import de.audi.atip.interapp.combi.bap.navi.data.CombiBAPNaviDestination;
import de.audi.atip.interapp.combi.bap.navi.data.CombiBAPNaviLaneGuidanceData;
import de.audi.atip.interapp.combi.bap.navi.data.CombiBAPNaviManeuverDescriptor;
import de.audi.atip.log.LogChannel;
import de.audi.atip.metrics.DateMetric;
import de.audi.atip.metrics.Distance;
import de.audi.tghu.navi.app.Navigation;
import de.audi.tghu.navi.app.cluster.BAPDistanceFormatter;
import de.audi.tghu.navi.app.cluster.ClusterService;
import de.audi.tghu.navi.app.cluster.ClusterViewMode;
import de.audi.tghu.navi.app.cluster.KOMOService;
import de.audi.tghu.navi.app.command.DSIResponseContainer;

public class BAPBridge {

    private static final String TAG = "BAPBridge";
    /* RGType sent to cluster: 0=RGI (BAP ManeuverDescriptor icons for HUD).
     * FPK has rgType=4 hardcoded in CombiBAPListener -- our BAP rgType=0 is for the
     * AppConnectorNavi FSG sync flow, not for view mode selection. */
    private static final int ACTIVE_RGTYPE = 0;  /* RGI -- BAP icons. maneuver_render handles LVDS video. */

    /* ExitView variants (BAP spec FctID 49).  EU/NAR are used by
     * sendExitView() which toggles between them to defeat AppConnectorNavi's
     * sendStatusIfChanged dedup; exitViewNum=0 makes the variant cosmetic.
     * ROW/ASIA kept for protocol parity even though they're not currently
     * selected -- if regional variant logic returns, the codes are here. */
    private static final int EXITVIEW_EU = 0;
    private static final int EXITVIEW_NAR = 1;

    /*
     * Fixed maneuver thresholds (meters), shared by Follow road and Hidden modes.
     * Indexed by CarPlaySettingsUi.getRgiFarTiming(): Early (0), Medium (1), Late (2).
     * These are intentionally static (no speed/time conversion at runtime).
     */
    private static final int[] CITY_THRESHOLDS_M = new int[]{ 1500, 750, 350 };
    private static final int[] HIGHWAY_THRESHOLDS_M = new int[]{ 3000, 2000, 1600 };
    private static final int HIGHWAY_STEP_THRESHOLD_M = 2000;
    /* "Hidden" far-route option: once open, the overlay closes again only this much past the
     * active reveal threshold, keeping quick successive turns open and preventing jitter flaps. */
    private static final int FAR_HIDE_HYSTERESIS_M = 150;
    private static final int BARGRAPH_ACTION_PERCENT_OF_PREPARE = 15;
    private static final int BARGRAPH_BLINK_PERCENT = 20;
    private static final int ACTION_BLINK_INTERVAL_MS = 600;

    private CombiBAPServiceNavi appConnectorNavi;
    private final BAPDistanceFormatter distanceFormatter =
        new BAPDistanceFormatter(new SilentLogChannel());

    private boolean initialized = false;
    /* Set only after the complete synchronous BAP start sequence has returned successfully.
     * RouteGuidance combines this with renderer FRAME_READY before exposing context 80. */
    private volatile boolean bapSessionStarted = false;
    private static final String ROUTE_TEXT_PENDING = "\u2026";
    /* U+25CC DOTTED CIRCLE, not a combining mark or an emoji sequence.
     * Present in VC's supplementary fonts; on-unit fallback still needs testing. */
    private static final String ROUTE_TIME_PREFIX = "\u25CC ";
    /* TurnToInfo_Status (FctID 20) BAPString wire limits in UTF-8 bytes. */
    private static final int TURN_TO_MAX_BYTES = 76;
    private static final int SIGN_POST_MAX_BYTES = 31;
    /* Reserve inside FPK1's 359 px PriorityLayoutContainer when FctID 20 is non-empty
     * (flag-2 distance label + optional flag-1 SignPost + separator). */
    private static final int TURN_TO_DIST_RESERVE_64 = 64 * 64;
    private static final int TURN_TO_MIN_WIDTH_64 = 180 * 64;
    /* BAP-BCL handoff settle timing between FctID 19 (CurrentPositionInfo) and
     * FctID 20 (TurnToInfo).  Both share segmented BCL channel 6 on AU491 VC, so
     * an unsegmented 2-byte FctID 20 clear overtakes a multi-frame segmented
     * FctID 19 update (~67 ms measured on-car) and briefly exposes the old road.
     * Stage the uncovering/covering write behind a settle floor plus BAP ACK
     * confirmation (with a hard ceiling so a lost ACK can never strand the UI). */
    private static final long ROUTE_TEXT_HANDOFF_MIN_MS = 180L;
    private static final long ROUTE_TEXT_HANDOFF_ACK_CHECK_MS = 120L;
    private static final long ROUTE_TEXT_HANDOFF_POST_ACK_MS = 60L;
    private static final long ROUTE_TEXT_HANDOFF_POLL_MS = 25L;
    private static final long ROUTE_TEXT_HANDOFF_MAX_MS = 450L;
    private static final long ROUTE_TEXT_HANDOFF_RETRY_MS = 500L;

    /* CarPlay owns FctID 19/20/21/22/46 for the whole active RGI interval. */
    private String latchedPositionText = "";
    private String latchedTurnTo = "";
    private String latchedSignPost = "";
    private String positionPrefix = "", positionSuffix = "";
    private final CurrentPositionScroll positionScroll = new CurrentPositionScroll();
    private final CurrentPositionScroll turnToScroll = new CurrentPositionScroll();
    private boolean turnToScrollActive = false;
    private String lastPositionSent;
    private String lastTurnToSent;
    private String lastSignPostSent = "";
    private String desiredSignPost = "";
    private boolean turnToClearPending = false;
    private boolean positionUpdatePending = false;
    private long routeTextHandoffArmedAtMs = 0L;
    private long routeTextHandoffAckAtMs = 0L;
    private long routeTextHandoffRetryAtMs = 0L;
    private long positionSentAtMs = 0L;
    private long turnToSentAtMs = 0L;
    private Object bapModuleFsgOwner;
    private de.audi.app.bap.fw.AbstractBAPModuleFSG bapModuleFsg;
    private boolean routeTextRetryPending = false;
    private boolean positionRestart = true;
    private boolean positionSendFailed;
    private boolean positionScrollChanged;
    private int positionManeuverIndex = -1, positionManeuverVersion = -1;
    private long positionRouteGeneration = -1L;
    private boolean routeTextPublished = false;
    /* User-selectable route-info representation. View changes always reset it
     * to 0; only the serialized RouteGuidance presentation worker mutates it. */
    private int infoPhase = 0;
    /* Explicit output caches allow View/OK to repaint immediately without
     * waiting for another iOS RGI delta. */
    private long lastEtaSeconds = -1L;
    private long lastTimeRemainingSeconds = -1L;
    private long lastTimeRemainingSampleSeconds = -1L;
    private int lastDistanceToDestinationM = -1;

    /* Approach mode controls only bargraph/blink timing. The real next-maneuver
     * descriptor remains visible at every distance. */
    private boolean inApproachZone = false;
    /* Track the primary maneuver's slot identity so we know when iOS
     * actually swapped the head of the list vs. just reordered/extended it.
     * mVer changes when the C hook reassigns a slot to a new iAP2 index. */
    private int lastFirstManeuverIdx = -1;
    private int lastFirstManeuverVer = -1;
    private long lastFirstRouteGeneration = -1L;
    private long lastFirstSourceRevision = -1L;
    /* Call-for-action blink phase: true=100%, false=0% */
    private boolean actionBlinkFull = true;
    private final Object distanceToManeuverLock = new Object();
    private boolean hasLastDistM = false;
    private int lastDistM = 0;
    private boolean lastBarOn = false;
    private int lastBar = 0;
    private int lastProgressState = RendererServer.PROGRESS_OFF;
    private Thread actionBlinkThread;
    private boolean actionBlinkThreadRunning = false;
    /* Monotonically increases on every start/stop.  Each spawned blink
     * thread captures the value at start time; on every iteration it
     * re-checks against the current counter and exits if a newer
     * generation has been allocated.  This guarantees a stale thread
     * (e.g., one we couldn't join in time) cannot survive into a new
     * approach-zone cycle and double up the bargraph blink. */
    private int actionBlinkGeneration = 0;
    private int blinkDistM = -1;
    private int blinkBargraphDenominatorM = -1;
    private boolean blinkArmed = false;
    private int exitViewNum = 0;
    /*
     * FSG sync(1) fix: AppConnectorNavi uses sendStatusIfChanged internally.
     * If exitView variant+num is unchanged, FctID 49 is not sent, sync(1) for
     * {23,18,49} never closes, and ManeuverDescriptor updates are silently
     * dropped.  Toggling the variant forces a "change" on every descriptor send.
     * Since exitViewNum=0 (no exit view), the variant is cosmetically irrelevant.
     */
    private int exitViewSendCount = 0;
    /* REPLACE: true from CarPlay connect (engageTakeover) to disconnect (disengageTakeover);
     * keeps onShutdown from reopening the RG gate when CarPlay nav merely ends mid-session. */
    private volatile boolean takeoverEngaged = false;
    private volatile boolean takeoverComplete = false;
    private boolean takeoverLogged = false;
    private boolean bapGuidanceOwned = false;
    /* "Hidden" far-route option: the overlay is closed on purpose, but the status bar keeps the
     * CarPlay route text. Honoured only by a route-end shutdown; a full session shutdown always
     * clears, whatever this says. */
    private volatile boolean infoOnly = false;
    private boolean clusterRouteInfoForced = false;
    private boolean gfxAvailableForced = false;
    private boolean nativeStopAttempted = false;
    /* Our rgActive forge is an overlay on shared HMI state, not our own flag: the whole
     * navigation app reads DSIResponseContainer.isRgActive() (StartRouteGuidanceSequences,
     * RgStopGuidanceGeneralCommand, RGStartGuidanceCalculatedRoute, ClusterViewMode ...).
     * Remember what the DSI last reported so releasing the overlay restores that value
     * instead of guessing -- a stale forged "true" sends the stock "start route guidance"
     * sequence down the add-stopover/replace-destination-on-active-route branch of a route
     * the nav core no longer guides, and it aborts on every attempt until the next reboot. */
    private boolean rgActiveForced = false;
    private boolean rgActiveSaved = false;
    /* A route-absent result is definite for connect-time takeover, but a stock route may
     * still be started later in the same CarPlay session.  Re-check that result once when
     * CarPlay RGI itself activates; a successfully issued stop remains session-final. */
    private boolean nativeStopWasRouteAbsent = false;
    private boolean nativeAbortIssued = false;
    private int nativeStopLogState = -1;

    private ClusterService csRef;
    private KOMOService komoService;
    private RendererServer rendererClient;
    private volatile PresentationListener presentationListener;

    /** Non-blocking edge used by RouteGuidance's presentation worker. */
    public interface PresentationListener {
        void onPresentationStateChanged(String reason);
    }

    public void setPresentationListener(PresentationListener listener) {
        presentationListener = listener;
    }

    private void notifyPresentationStateChanged(String reason) {
        PresentationListener l = presentationListener;
        if (l == null) return;
        try { l.onPresentationStateChanged(reason); }
        catch (Throwable t) { Log.w(TAG, "presentation listener failed: " + t); }
    }

    private static final class SilentLogChannel extends LogChannel {
        public void log(int level, String pattern,
                        Object a, Object b, Object c, Object d,
                        long l1, long l2, long l3, int flags, Throwable t) {
            /* no-op */
        }
        public void log(int level, int messageId,
                        Object a, Object b, Object c, Object d,
                        long l1, long l2, long l3, int flags, Throwable t) {
            /* no-op */
        }
    }

    private static final class FormattedDistance {
        final int value;
        final int unit;

        FormattedDistance(int value, int unit) {
            this.value = value;
            this.unit = unit;
        }
    }

    private synchronized void resetActionBlinkState() {
        actionBlinkFull = true;
        blinkDistM = -1;
        blinkBargraphDenominatorM = -1;
        blinkArmed = false;
    }

    private synchronized void updateActionBlinkContext(boolean armed, int distM, int bargraphDenominatorM) {
        blinkArmed = armed;
        blinkDistM = distM;
        blinkBargraphDenominatorM = bargraphDenominatorM;
        if (!armed || distM <= 0 || bargraphDenominatorM <= 0 || distM > bargraphDenominatorM) {
            actionBlinkFull = true;
        }
    }


    private void startActionBlinkThread() {
        final int myGen;
        synchronized (this) {
            if (actionBlinkThreadRunning) return;
            actionBlinkThreadRunning = true;
            myGen = ++actionBlinkGeneration;
            actionBlinkThread = new Thread(new Runnable() {
                public void run() {
                    actionBlinkLoop(myGen);
                }
            }, "BAPActionBlink");
            actionBlinkThread.setDaemon(true);
            actionBlinkThread.start();
        }
    }

    private void stopActionBlinkThread() {
        Thread t;
        synchronized (this) {
            if (!actionBlinkThreadRunning) return;
            actionBlinkThreadRunning = false;
            /* Bump generation immediately so any wakeup of the old thread
             * (even after this method returns without successful join)
             * sees a stale generation and exits cleanly. */
            ++actionBlinkGeneration;
            t = actionBlinkThread;
            actionBlinkThread = null;
            resetActionBlinkState();
        }
        if (t != null) {
            t.interrupt();
            try { t.join(500); } catch (InterruptedException e) { /* ignore */ }
            if (t.isAlive()) {
                /* Thread didn't honor interrupt within 500 ms.  Generation
                 * bump above guarantees it can't actually mutate state
                 * after waking up, so this is a soft warning, not a leak
                 * of behavior. */
                Log.w(TAG, "Blink thread still alive after join(500); orphaned by generation bump");
            }
        }
    }

    private void actionBlinkLoop(int myGen) {
        while (true) {
            try {
                Thread.sleep(ACTION_BLINK_INTERVAL_MS);
            } catch (InterruptedException e) {
                /* loop continues; stop is signaled inside sendActionBlinkTick
                 * via generation check */
            }
            /* Authoritative generation + state check happens atomically
             * inside sendActionBlinkTick(myGen) under synchronized(this).
             * No outer unsynchronized check — reading non-volatile fields
             * here could see stale values and prematurely kill a live
             * thread.  When stop is requested, sendActionBlinkTick will
             * observe the new generation and return; we still return
             * here because we want to exit the loop too. */
            if (!sendActionBlinkTick(myGen)) {
                return;
            }
        }
    }

    /**
     * Emit one blink tick for the calling thread's generation.  Returns
     * true if the loop should continue, false if this thread is now an
     * orphan (generation bumped) and should exit.
     *
     * Generation check + state read + send are all inside one
     * synchronized(this) block, mutually exclusive with start/stop and
     * resetActionBlinkState().  No way for an orphan thread to send a
     * tick using a fresh generation's state.
     */
    private boolean sendActionBlinkTick(int myGen) {
        synchronized (this) {
            if (myGen != actionBlinkGeneration) return false;
            if (!blinkArmed || blinkDistM <= 0 || blinkBargraphDenominatorM <= 0
                    || blinkDistM > blinkBargraphDenominatorM) return true;
            int linBargraph = (blinkDistM * 100) / blinkBargraphDenominatorM;
            if (linBargraph < 0) linBargraph = 0;
            if (linBargraph > 100) linBargraph = 100;
            if (linBargraph >= BARGRAPH_BLINK_PERCENT) {
                actionBlinkFull = true;
                return true;
            }
            try {
                publishNextBlinkPhase(blinkDistM);
            } catch (Exception e) {
                Log.e(TAG, "Action blink tick failed", e);
            }
        }
        return true;
    }

    private void publishNextBlinkPhase(int meters) throws Exception {
        int bargraph = actionBlinkFull ? 100 : 0;
        int progress = actionBlinkFull ? RendererServer.PROGRESS_BLINK_HIGH : RendererServer.PROGRESS_BLINK_LOW;
        actionBlinkFull = !actionBlinkFull;
        sendDistanceToManeuverRaw(meters, true, bargraph, progress);
    }

    private synchronized void publishBlinkDistanceForManeuver(int meters) throws Exception {
        boolean sameDistance;
        synchronized (distanceToManeuverLock) {
            sameDistance = hasLastDistM && lastDistM == meters
                && (lastProgressState == RendererServer.PROGRESS_BLINK_HIGH
                    || lastProgressState == RendererServer.PROGRESS_BLINK_LOW);
        }
        if (sameDistance) replayDistanceToManeuver();
        else publishNextBlinkPhase(meters);
    }

    /** Withdraw the cached distance and progress when their maneuver changes. */
    private synchronized void clearDistanceToManeuverCache() {
        synchronized (distanceToManeuverLock) {
            hasLastDistM = false;
            lastDistM = 0;
            lastBarOn = false;
            lastBar = 0;
            lastProgressState = RendererServer.PROGRESS_OFF;
        }
    }

    /** Send distance through AppConnectorNavi using native formatter rules. */
    private void sendDistanceToManeuverRaw(int meters, boolean bargraphOn, int bargraph) throws Exception {
        sendDistanceToManeuverRaw(meters,bargraphOn,bargraph,
            bargraphOn ? RendererServer.PROGRESS_FILL : RendererServer.PROGRESS_OFF);
    }

    /* Serialize snapshot + BAP emission + VC enqueue with the action-blink worker.
     * Lock order stays this -> distanceToManeuverLock -> renderer queue. */
    private synchronized void sendDistanceToManeuverRaw(int meters, boolean bargraphOn, int bargraph,
                                           int progressState) throws Exception {
        if(meters<=0 || !bargraphOn) progressState=RendererServer.PROGRESS_OFF;
        synchronized (distanceToManeuverLock) {
            if (meters > 0) {
                hasLastDistM = true;
                lastDistM = meters;
                lastBarOn = bargraphOn;
                lastBar = bargraph;
                lastProgressState = progressState;
            } else {
                hasLastDistM = false;
                lastDistM = 0;
                lastBarOn = false;
                lastBar = 0;
                lastProgressState = RendererServer.PROGRESS_OFF;
            }
        }

        if (meters <= 0) {
            bargraphOn = false;
            bargraph = 0;
        }

        FormattedDistance fd = formatDistanceToTurn(meters);
        appConnectorNavi.updateDistanceToNextManeuver(fd.value, fd.unit, bargraphOn, bargraph);
        /* BAP confirmed emitted → push same state to renderer so HUD bar
         * flips at the same moment as VC.  Derive renderer level/mode from
         * the BAP parameters directly — no shared mutable, no race. */
        if (rendererClient != null && customRendererStarted && !rendererManeuverPending) {
            try {
                int crLevel = bargraphOn ? (bargraph * 16) / 100 : 0;
                if (crLevel > 16) crLevel = 16;
                int crMode = bargraphOn ? 1 : 0;
                noteRendererSendResult(rendererClient.sendProgress(crLevel, crMode, progressState));
            } catch (Throwable t) {
                noteRendererSendResult(false);
                /* BAP already sent; renderer will resync on next tick */
            }
        }
    }

    /** Replay the same HUD phase atomically; a blink tick cannot overtake the cache read. */
    private synchronized void replayDistanceToManeuver() throws Exception {
        boolean haveCached;
        int cachedDistM;
        boolean cachedBarOn;
        int cachedBar;
        int cachedProgress;
        synchronized (distanceToManeuverLock) {
            haveCached = hasLastDistM;
            cachedDistM = lastDistM;
            cachedBarOn = lastBarOn;
            cachedBar = lastBar;
            cachedProgress = lastProgressState;
        }
        if (haveCached) {
            sendDistanceToManeuverRaw(cachedDistM, cachedBarOn, cachedBar, cachedProgress);
        } else {
            sendDistanceToManeuverRaw(0, false, 0);
        }
    }

    private void sendDistanceToDestinationRaw(int meters, boolean isStopOver) {
        FormattedDistance fd = formatDistanceToDestination(meters);
        appConnectorNavi.updateDistanceToDestination(fd.value, fd.unit, isStopOver);
    }

    private FormattedDistance formatDistanceToTurn(int meters) {
        if (meters <= 0) return new FormattedDistance(-1, 0);
        try {
            boolean metric = isMetricDistanceUnits();
            BAPDistanceFormatter.BAPDistance d = distanceFormatter.formatDistanceToTurn(meters, metric);
            return new FormattedDistance(d.getValue(), d.getUnit());
        } catch (Throwable t) {
            Log.w(TAG, "formatDistanceToTurn failed, using invalid distance: " + t.getMessage());
            return new FormattedDistance(-1, 0);
        }
    }

    private FormattedDistance formatDistanceToDestination(int meters) {
        if (meters <= 0) return new FormattedDistance(-1, 0);
        try {
            boolean metric = isMetricDistanceUnits();
            BAPDistanceFormatter.BAPDistance d = distanceFormatter.formatDistanceToDestination(meters, metric);
            return new FormattedDistance(d.getValue(), d.getUnit());
        } catch (Throwable t) {
            Log.w(TAG, "formatDistanceToDestination failed, using invalid distance: " + t.getMessage());
            return new FormattedDistance(-1, 0);
        }
    }

    private static boolean isMetricDistanceUnits() {
        try {
            int unit = Distance.getSystemUnit();
            return unit == Distance.KM || unit == Distance.METERS || unit == Distance.NONE;
        } catch (Throwable t) {
            return true;
        }
    }



    /* ============================================================
     * Initialization
     * ============================================================ */

    public boolean init(Object naviService) {
        if (initialized) return true;

        try {
            if (!(naviService instanceof CombiBAPServiceNavi)) {
                String cls = (naviService != null) ? naviService.getClass().getName() : "null";
                Log.e(TAG, "Init failed: service is not CombiBAPServiceNavi (" + cls + ")");
                return false;
            }
            this.appConnectorNavi = (CombiBAPServiceNavi) naviService;

            initialized = true;
            Log.i(TAG, "Initialized successfully (AppConnectorNavi only): " + naviService.getClass().getName());
            return true;

        } catch (Exception e) {
            Log.e(TAG, "Init failed", e);
            return false;
        }
    }

    /**
     * Reach into the HMI Navigation singleton and command native nav
     * (running in AppStartATF) to cancel its current route guidance.
     * Necessary before we set blockRouteGuidance=true: once the gate is
     * closed, native nav's own cancel BAP messages are also dropped, so
     * the user can't dismiss it from the cluster.
     *
     * Path verified against decompiled MU1316 lsd.jar:
     *   Navigation.getInstance().getRouteManager() -> IRouteManager
     *   IRouteManager extends IStartGuidanceManager -> stopRouteGuidance()
     *   RouteManager.stopRouteGuidance() builds and executes the
     *   "stop route guidance" CommandList that walks every component down
     *   (BAP RG state off, route data cleared, KOMO disabled, etc).
     */
    private void logNativeStopEdge(int state, String message, boolean warning) {
        if (nativeStopLogState == state) return;
        nativeStopLogState = state;
        if (warning) Log.w(TAG, message);
        else Log.i(TAG, message);
    }

    /** @return true only after RouteManager supplied a definite result.  A null singleton,
     *  null RouteManager or transient exception is PENDING and must be retried by startRetry. */
    private boolean tryStopNativeNavigation() {
        DSIResponseContainer container = csRef != null ? csRef.getDSIResponseContainer() : null;
        boolean nativeRgRunning = container != null
            && (container.isRgActive() || container.getRgRouteCalculationState() != 0);

        /* Issue the cluster-side abort signal only when native RG is actually running
         * or calculating; otherwise calling setRouteGuidanceAborted() and queueing
         * RgStopGuidanceGeneralCommand on NavigationJobs races with CarPlay RGI startup. */
        if (nativeRgRunning && !nativeAbortIssued && csRef != null) {
            try {
                csRef.setRouteGuidanceAborted();
                nativeAbortIssued = true;
                Log.i(TAG, "Pre-gate: csRef.setRouteGuidanceAborted() ok");
            } catch (Throwable t) {
                Log.w(TAG, "Pre-gate: setRouteGuidanceAborted: " + t.getMessage());
            }
        }

        try {
            de.audi.tghu.navi.app.Navigation navi =
                de.audi.tghu.navi.app.Navigation.getInstance();
            if (navi == null) {
                nativeStopWasRouteAbsent = false;
                logNativeStopEdge(1,
                    "Pre-gate: PENDING — Navigation.getInstance() is null", true);
                return false;
            }
            de.audi.tghu.navi.app.routeguidance.IRouteManager rm = navi.getRouteManager();
            if (rm == null) {
                nativeStopWasRouteAbsent = false;
                logNativeStopEdge(2,
                    "Pre-gate: PENDING — RouteManager is null", true);
                return false;
            }
            if (!nativeRgRunning) {
                /* Scrub any stale savedRGActive=true in NVRAM from older builds that
                 * forged DSIResponseContainer.setRgActive(true), so RoutePersistenceController
                 * never auto-resumes a historical Audi Nav route on a subsequent stop/start. */
                if (container != null && !container.isRgActive()
                        && rm instanceof de.audi.tghu.navi.app.routeguidance.RouteManager) {
                    try {
                        ((de.audi.tghu.navi.app.routeguidance.RouteManager) rm)
                            .notifyPowerListenerOnEnterState(2, 0);
                    } catch (Throwable ignore) {}
                }
                nativeStopWasRouteAbsent = true;
                logNativeStopEdge(3,
                    "Pre-gate: DONE — native RG already inactive", false);
                return true;
            }
            /* Skip work if no active route — stopRouteGuidance() is a heavy
             * CommandList walk; harmless on idle but spammy in the log. */
            org.dsi.ifc.navigation.Route route = rm.getRoute();
            if (route == null) {
                nativeStopWasRouteAbsent = true;
                logNativeStopEdge(3,
                    "Pre-gate: DONE — native route already absent", false);
                return true;
            }
            rm.stopRouteGuidance();
            nativeStopWasRouteAbsent = false;
            logNativeStopEdge(4,
                "Pre-gate: DONE — RouteManager.stopRouteGuidance() issued", false);
            return true;
        } catch (Throwable t) {
            nativeStopWasRouteAbsent = false;
            logNativeStopEdge(5, "Pre-gate: PENDING — stopRouteGuidance failed: "
                    + t.getClass().getName() + ": " + t.getMessage(), true);
            return false;
        }
    }

    /**
     * Get ClusterService via Navigation singleton and install native BAP gate.
     * Non-fatal - if this fails, native RG stream won't be blocked.
     */
    private void initClusterAccess() {
        try {
            Navigation navi = Navigation.getInstance();
            if (navi == null) {
                Log.w(TAG, "ClusterAccess: Navigation.getInstance() returned null");
                return;
            }
            ClusterService cs = navi.getClusterService();
            if (cs == null) {
                Log.w(TAG, "ClusterAccess: ClusterService is null");
                return;
            }
            this.csRef = cs;
            this.komoService = cs.getKomoService();
            if (this.komoService != null) {
                Log.i(TAG, "KOMO service acquired");
            } else {
                Log.w(TAG, "KOMO service is null (non-fatal, LVDS video won't work)");
            }

            Log.i(TAG, "ClusterAccess init OK");
        } catch (Exception e) {
            Log.w(TAG, "ClusterAccess setup failed (non-fatal): " + e.getMessage());
        }
    }

    /**
     * Force cluster acceptance flags so VC accepts RGI BAP messages.
     * Uses ClusterService.setCarPlayRgiActive(active) instead of mutating
     * DSIResponseContainer.setRgActive(true), so RoutePersistenceController
     * never mistakes CarPlay RGI for an active Audi Nav route on standby entry.
     */
    private void forceClusterRouteInfoState(boolean active) {
        if (csRef == null) return;
        if (!active && !clusterRouteInfoForced) return;

        try {
            csRef.setCarPlayRgiActive(active);
        } catch (Exception e) {
        }

        if (active) {
            try { csRef.updateRGIString(new short[]{1}); }
            catch (Exception e) { Log.w(TAG, "force rgiValid=true failed: " + e.getMessage()); }
        } else {
            boolean nativeActive = false;
            try { nativeActive = csRef.isNativeRgActive(); } catch (Throwable ignored) { }
            if (!nativeActive) {
                try { csRef.updateRGIString(null); }
                catch (Exception e) { Log.w(TAG, "force rgiValid=false failed: " + e.getMessage()); }
            }
        }
        clusterRouteInfoForced = active;

        try { csRef.triggerRefreshRGIValid(); }
        catch (Exception e) { Log.w(TAG, "refreshRGIValid failed: " + e.getMessage()); }
    }


    /* ============================================================
     * REPLACE-mode takeover (connect-time, session-long)
     * ============================================================ */

    /** REPLACE: on CarPlay CONNECT (not just when CarPlay navigates), cancel any in-flight
     *  stock route guidance and shut the native RG BAP gate for the whole session, so the
     *  cluster never shows the stock navigator's RG.  Our own maneuvers ride appConnectorNavi
     *  (raw OSGi, never gated), so they are unaffected.  Idempotent.
     *  If ClusterService isn't up yet the gate install no-ops here; onStart() re-tries
     *  the lazy init when CarPlay nav begins — the connect-time CANCEL still fires via the
     *  Navigation singleton regardless. */
    /** @return true once the native RG gate is actually installed+shut; false if ClusterService
     *  isn't up yet so the caller (RgdModule) keeps retrying — otherwise a connected session with
     *  no CarPlay navigation would run with stock RG never blocked. */
    public boolean isTakeoverEngaged() { return takeoverEngaged; }
    public boolean isTakeoverComplete() { return takeoverComplete; }
    public boolean isBapGuidanceOwned() { return bapGuidanceOwned; }

    public boolean engageTakeover() {
        if (!initialized) return false;
        try {
            takeoverEngaged = true;
            if (csRef == null) initClusterAccess();
            if (!nativeStopAttempted) {
                nativeStopAttempted = tryStopNativeNavigation();
            }
            if (!nativeStopAttempted) return false;
            if (com.luka.carplay.core.AltScreenNavStatusGate.setRouteGuidanceBlocked(true)) {
                takeoverComplete = true;
                if (!takeoverLogged) {
                    takeoverLogged = true;
                    Log.i(TAG, "REPLACE: takeover engaged (stock nav cancelled, RG gate shut)");
                }
                return true;
            }
            return false;
        } catch (Throwable t) {
            Log.w(TAG, "engageTakeover failed: " + t);
            return false;
        }
    }

    /** REPLACE: on disconnect, reopen the native RG gate so stock nav works normally again. */
    public void disengageTakeover() {
        try {
            takeoverEngaged = false;
            takeoverComplete = false;
            takeoverLogged = false;
            bapGuidanceOwned = false;
            /* Last chance to hand the container back its DSI value: onShutdown may never have
             * run (CarPlay yanked without a route ever starting), and a leaked forge outlives
             * the phone -- native route guidance then aborts until the head unit reboots. */
            forceClusterRouteInfoState(false);
            nativeStopAttempted = false;
            nativeStopWasRouteAbsent = false;
            nativeAbortIssued = false;
            nativeStopLogState = -1;
            com.luka.carplay.core.AltScreenNavStatusGate.setRouteGuidanceBlocked(false);
            Log.i(TAG, "REPLACE: takeover disengaged (stock RG gate reopened)");
        } catch (Throwable t) { /* ignore */ }
    }

    /* ============================================================
     * Lifecycle
     * ============================================================ */

    public boolean onStart() {
        if (!initialized) return false;

        try {
            if (bapSessionStarted) bapGuidanceOwned = true;
            bapSessionStarted = false;
            clearPositionScroll();
            infoOnly = false;   /* a (re)opened session owns the text again */
            inApproachZone = false;
            latchedPositionText = "";
            latchedTurnTo = "";
            latchedSignPost = "";
            routeTextPublished = false;
            infoPhase = 0;
            lastEtaSeconds = -1L;
            lastTimeRemainingSeconds = -1L;
            lastTimeRemainingSampleSeconds = -1L;
            lastDistanceToDestinationM = -1;
            lastFirstManeuverIdx = -1;
            lastFirstManeuverVer = -1;
            lastFirstRouteGeneration = -1L;
            resetActionBlinkState();
            clearDistanceToManeuverCache();
            /* Action blink thread starts/stops with approach zone enter/exit
             * (see update() near approachChanged) — not on session start.
             * Outside approach zone the thread does nothing useful, and its
             * 600 ms wakeups otherwise add scheduler pressure for the entire
             * session even when the bargraph isn't pulsing. */

            /*
             * Lazy-init cluster hooks (native stream gate).
             * Navigation singleton may not be available at init() time.
             */
            if (csRef == null) {
                initClusterAccess();
            }

            /*
             * Politely abort any in-flight native route-guidance session
             * BEFORE we slam the BAP gate shut.  Without this, native nav
             * stays stuck on its old route, iOS Maps detects external nav
             * still busy on the cluster, and we get the rapid STOP_LOCATION
             * cycle that makes both navs unusable.
             *
             * setRouteGuidanceAborted() alone only updates cluster UI state
             * — it does NOT command native nav (in AppStartATF) to abort.
             * For that we need to reach into Navigation singleton and call
             * a real cancelRoute / stopGuidance method, but the exact name
             * differs between firmware variants and we don't have a header.
             * Probe several canonical names via reflection — first one that
             * exists wins.
             */
            if (!nativeStopAttempted || nativeStopWasRouteAbsent) {
                nativeStopAttempted = tryStopNativeNavigation();
                if (!nativeStopAttempted) {
                    return false;
                }
            }

            /* FctIDs 19/20 are shared with stock outside RGI. Claim them only for the
             * interval in which this bridge publishes CarPlay route text. */
            com.luka.carplay.core.AltScreenNavStatusGate.setCurrentPositionInfoBlocked(true);
            /* Block native route-guidance BAP stream during CarPlay RG. */
            com.luka.carplay.core.AltScreenNavStatusGate.setRouteGuidanceBlocked(true);

            /* Expose the primed displayable 98 before publishing guidance when
             * available. HUD startup can still proceed while the renderer connects. */
            rendererPrewarming = false;
            startCustomRenderer(true);            /* non-blocking; readiness edges drive completion */

            /* Now safe to set cluster state flags — our window is displayable 98;
             * ctx 80 makes the encoder read it via setActiveDisplayable(4,98). */
            forceClusterRouteInfoState(true);

            /*
             * Guidance start -- BAP text overlays for HUD + VC text.
             *
             * 1. RGStatus(1) - FctID 17 -> triggers startSync(0) for {17,39,23,18,49}
             * 2. Complete sync(0) window: rgType(39), descriptor(23), distance(18), exitView(49)
             */
            bapGuidanceOwned = true;
            appConnectorNavi.updateRGStatus(1);                                      /* FctID 17 -> sync(0) */
            appConnectorNavi.updateActiveRGType(ACTIVE_RGTYPE);                      /* FctID 39 */

            /* Sync(0) FctIDs: descriptor, distance, exitView */
            sendFollowStreet();                                                      /* FctID 23 */
            sendDistanceToManeuverRaw(0, false, 0);                                  /* FctID 18 */
            sendExitView();                                                          /* FctID 49 */

            Log.i(TAG, "Started (rgType=" + ACTIVE_RGTYPE
                + ", cr=" + customRendererStarted + ")");
            bapSessionStarted = true;
            /* Keep the VC's empty "---" shell out while route text is pending.
             * Update FctID 19 before clearing FctID 20 so stale FctID 19 never flashes. */
            try {
                appConnectorNavi.updateCurrentPositionInfo(ROUTE_TEXT_PENDING);
                appConnectorNavi.updateTurnToInfo("", "");
            } catch (Throwable t) {
                Log.w(TAG, "BAP FctID 19/20 startup fallback failed: " + t);
            }
            return true;

        } catch (Throwable e) {
            bapSessionStarted = false;
            clearPositionScroll();
            rollbackFailedStart();
            Log.e(TAG, "onStart error: " + e.getClass().getName() + ": " + e.getMessage());
            return false;
        }
    }

    /** Undo every externally visible stage of a partially completed onStart().  CarPlayApp and
     * RouteGuidance are allowed to retry, so leaving RGStatus=1, gfxAvailable, or a half-owned
     * renderer here would make the retry non-idempotent.  The session-long native-RG gate remains
     * shut; engageTakeover/disengageTakeover own that independently. */
    private void rollbackFailedStart() {
        clearPositionScroll();
        try { appConnectorNavi.updateRGStatus(0); } catch (Throwable t) { }
        try { appConnectorNavi.updateActiveRGType(0); } catch (Throwable t) { }
        try { sendNoSymbol(); } catch (Throwable t) { }
        try { sendDistanceToManeuverRaw(0, false, 0); } catch (Throwable t) { }
        try { sendExitView(); } catch (Throwable t) { }
        try { appConnectorNavi.updateManeuverState(0); } catch (Throwable t) { }
        try { appConnectorNavi.updateTurnToInfo("", ""); } catch (Throwable t) { }
        try { appConnectorNavi.updateCurrentPositionInfo(""); } catch (Throwable t) { }
        try { stopCustomRenderer(false); } catch (Throwable t) { }
        /* Release the rgActive overlay here, not inside stopCustomRenderer: a throw in the
         * renderer teardown must not leave shared HMI state forged. */
        forceClusterRouteInfoState(false);
        forceGfxAvailable(false);
        bapSessionStarted = false;
        bapGuidanceOwned = false;
        rendererPrimed = false;
        crConsecutiveSendFailures = 0;
        /* Release FctIDs 19/20 only after our cleanup transaction has completed,
         * so stock cannot overwrite route text in the middle of rollback. */
        com.luka.carplay.core.AltScreenNavStatusGate.setCurrentPositionInfoBlocked(false);
        if (!takeoverEngaged) {
            nativeStopAttempted = false;
            nativeStopWasRouteAbsent = false;
            nativeAbortIssued = false;
            nativeStopLogState = -1;
            com.luka.carplay.core.AltScreenNavStatusGate.setRouteGuidanceBlocked(false);
        }
        Log.w(TAG, "onStart rollback complete");
    }

    public void onStop() {
        if (!initialized) return;

        try {
            if (bapSessionStarted) bapGuidanceOwned = true;
            bapSessionStarted = false;
            clearPositionScroll();
            /* Lightweight stop — reset internal state only.
             * No BAP teardown, no renderer kill. iOS sends transient route_state=0
             * during maneuver transitions; full teardown causes HUD flicker + renderer
             * black screen. BAP teardown happens in onShutdown() on real disconnect. */
            stopActionBlinkThread();
            inApproachZone = false;
            latchedPositionText = "";
            latchedTurnTo = "";
            latchedSignPost = "";
            routeTextPublished = false;
            infoPhase = 0;
            lastFirstManeuverIdx = -1;
            lastFirstManeuverVer = -1;
            lastFirstRouteGeneration = -1L;
        } catch (Exception e) {
            Log.e(TAG, "onStop error", e);
        }
    }

    /**
     * Full shutdown — BAP teardown + renderer socket teardown.
     * Called on actual CarPlay disconnect or stop().
     */
    public void onShutdown() { shutdown(false); }

    /** Route end preserves the last surface through VC hide and reuses its connection.
     * Session shutdown always releases them, independently of module stop ordering. */
    public void onRouteEnd() { shutdown(true); }

    private void shutdown(boolean preserveSurface) {
        if (!initialized) return;

        try {
            rendererPrewarming = false;
            boolean hadBap = bapSessionStarted || bapGuidanceOwned || takeoverEngaged;
            if (bapSessionStarted) bapGuidanceOwned = true;
            bapSessionStarted = false;
            clearPositionScroll();
            /* Defensive: stop action blink (it's also stopped on approach
             * zone exit, but onShutdown can be called from non-approach
             * states too — e.g., disconnect mid-route). */
            stopActionBlinkThread();
            latchedPositionText = "";
            latchedTurnTo = "";
            latchedSignPost = "";
            routeTextPublished = false;
            infoPhase = 0;
            lastEtaSeconds = -1L;
            lastTimeRemainingSeconds = -1L;
            lastTimeRemainingSampleSeconds = -1L;
            lastDistanceToDestinationM = -1;

            /*
             * Guidance stop — full BAP teardown ONLY when CarPlay owned BAP guidance or
             * session takeover. When Route Guidance = OFF (never started, takeover disengaged),
             * leave raw appConnectorNavi untouched so active stock Audi Navigation is never wiped.
             */
            boolean keepText = infoOnly && preserveSurface;
            if (hadBap) {
                try { appConnectorNavi.updateRGStatus(0); }
                catch (Throwable t) { Log.w(TAG, "onShutdown: RGStatus clear failed: " + t); }
                try { appConnectorNavi.updateActiveRGType(0); }
                catch (Throwable t) { Log.w(TAG, "onShutdown: ActiveRGType clear failed: " + t); }
                try { sendNoSymbol(); }
                catch (Throwable t) { Log.w(TAG, "onShutdown: descriptor clear failed: " + t); }
                try { sendDistanceToManeuverRaw(0, false, 0); }
                catch (Throwable t) { Log.w(TAG, "onShutdown: maneuver distance clear failed: " + t); }
                try { sendExitView(); }
                catch (Throwable t) { Log.w(TAG, "onShutdown: ExitView clear failed: " + t); }
                try { appConnectorNavi.updateManeuverState(0); }
                catch (Throwable t) { Log.w(TAG, "onShutdown: maneuver state clear failed: " + t); }
                if (!keepText) {
                    try { appConnectorNavi.updateTurnToInfo("", ""); }
                    catch (Throwable t) { Log.w(TAG, "onShutdown: TurnToInfo clear failed: " + t); }
                    try { appConnectorNavi.updateCurrentPositionInfo(""); }
                    catch (Throwable t) { Log.w(TAG, "onShutdown: CurrentPositionInfo clear failed: " + t); }
                }
                try { sendDistanceToDestinationRaw(0, false); }
                catch (Throwable t) { Log.w(TAG, "onShutdown: destination distance clear failed: " + t); }
                try { appConnectorNavi.updateTimeToDestination(0, 0, -1); }
                catch (Throwable t) { Log.w(TAG, "onShutdown: destination time clear failed: " + t); }
                try {
                    appConnectorNavi.updateDestinationInfo(
                        new CombiBAPDestinationInfo(new CombiBAPNaviDestination()));
                } catch (Throwable t) { Log.w(TAG, "onShutdown: destination info clear failed: " + t); }
                try { appConnectorNavi.updateLaneGuidance(false, new CombiBAPNaviLaneGuidanceData[0]); }
                catch (Throwable t) { Log.w(TAG, "onShutdown: lane guidance clear failed: " + t); }
                /* CarPlay RGI no longer owns FctIDs 19/20. Keep the rest of native RG
                 * gated until phone disconnect, but let stock update route text. */
                if (!keepText)
                    com.luka.carplay.core.AltScreenNavStatusGate.setCurrentPositionInfoBlocked(false);
            }

            stopCustomRenderer(preserveSurface);
            forceClusterRouteInfoState(false);
            /* CarPlay session ending — release the renderer listen socket
             * (port :19800).  stopCustomRenderer keeps it bound for fast
             * route restarts within a session; full session shutdown
             * actually closes it. */
            if (rendererClient != null && !preserveSurface) {
                rendererClient.setStateListener(null);
                rendererClient.dispose();
                rendererClient = null;
            }
            rendererPrimed = false;
            if (!preserveSurface) infoOnly = false;   /* full session shutdown always clears */
            /* REPLACE: keep the native RG gate SHUT for the whole connected session.
             * This path also runs when navigation ends within a session, so without
             * this guard the gate would reopen mid-session and stock nav RG could reappear on
             * the cluster.  disengageTakeover() (on real disconnect) is the only reopen. */
            if (!takeoverEngaged)
                com.luka.carplay.core.AltScreenNavStatusGate.setRouteGuidanceBlocked(false);

            /* The cluster RG-state override is always dropped above: forceClusterRouteInfoState
             * restores the value the DSI last reported, so a native route that really is
             * guiding keeps rgActive=true (its "Cancel Map Guidance" still reaches
             * RgStopGuidanceGeneralCommand) while an idle nav core gets its honest false back. */
            forceGfxAvailable(false);

            Log.i(TAG, "Shutdown (full teardown)");
        } catch (Exception e) {
            Log.e(TAG, "onShutdown error", e);
        }
    }

    /* ============================================================
     * Update
     * ============================================================ */

    public boolean update(RouteGuidance.State s) {
        if (!initialized || s == null) return false;

        int failureSerial = rendererSendFailureSerial;
        int dirty = s.dirtyMask;
        cacheTravelInfo(s, dirty);
        if (dirty == 0) return false;
        int crIconMask = RouteGuidance.State.DIRTY_ROUTE_STATE
            | RouteGuidance.State.DIRTY_MANEUVER_ICON
            | RouteGuidance.State.DIRTY_MANEUVER_LIST
            | RouteGuidance.State.DIRTY_MANEUVER_COUNT;
        if ((dirty & crIconMask) != 0) {
            synchronized (this) {
                // Neither this update nor the blink worker may paint the old
                // arrow with the next maneuver's progress before it is queued.
                rendererManeuverPending = true;
            }
        }

        try {
            /*
             * Explicit clear: count dropped to 0.  But only treat it as a real clear
             * if the route itself is inactive (routeState < 1).
             */
            boolean explicitClear = ((dirty & RouteGuidance.State.DIRTY_MANEUVER_COUNT) != 0)
                && (s.maneuverCount == 0)
                && (s.routeState <= 0);
            int distM = s.distManeuverM;
            boolean hasManeuverList = s.maneuverOrder != null && s.maneuverOrder.length > 0;
            boolean hasAnyManeuver = (s.maneuverCount > 0);
            boolean shouldClearManeuver = (s.maneuverCount == 0) && (s.routeState <= 0);

            ManeuverPresentation maneuver = ManeuverPresentation.resolve(s, bapSessionStarted);
            int firstIdx = maneuver.slot;
            int type0 = firstIdx >= 0 ? s.mType[firstIdx] : -1;
            boolean showManeuver = maneuver.hasManeuver();

            /* Highway-aware prepare thresholds (meters).
             *
             * iOS sends `step.distance` (= s.mDistance[idx]) — the length of
             * the route segment between the previous maneuver and this one.
             * Long step (>2 km) = highway/limited-access road; short step
             * = city.  This catches `MT_KEEP_RIGHT` / `MT_LEFT_TURN` on
             * highways which the type-based check would miss.
             * Fallback: when step length unknown (route setup), fall back
             * to the maneuver-type heuristic. */
            int prepareThreshold = prepareThresholdM(s, firstIdx);
            boolean isHighway = isHighwayStep(s, firstIdx);
            /* Keep bargraph & call-for-action blink anchored to the baseline prepare range
             * (1500 m city -> 225 m bargraph / <45 m blink; 3000 m highway -> 450 m / <90 m)
             * independent of the user's far-route Preview Timing setting. */
            int bargraphBaseM = isHighway ? HIGHWAY_THRESHOLDS_M[0] : CITY_THRESHOLDS_M[0];
            int bargraphDenominatorM = getBargraphDenominatorM(s, firstIdx, bargraphBaseM);
            updateActionBlinkContext(
                hasManeuverList && showManeuver && (bargraphDenominatorM > 0) && !shouldClearManeuver && !explicitClear,
                distM, bargraphDenominatorM);
            if (!showManeuver) stopActionBlinkThread();

            /*
             * Approach zone detection.
             *
             * Reset cached state only when the PRIMARY maneuver actually
             * changes — not on every list update.  iOS sends DIRTY_MANEUVER_LIST
             * for additions/reorders too; resetting in those cases caused a
             * one-frame flicker to FOLLOW_STREET when distM was transiently
             * unknown (slot reassign in the same delta).
             *
             * "Primary changed" = different slot index OR same slot but new
             * mVer (LRU reassigned the slot to a different iAP2 index). */
            int currentFirstVer = (firstIdx >= 0 && s.mVer != null
                    && firstIdx < s.mVer.length) ? s.mVer[firstIdx] : -1;
            boolean primaryChanged = (firstIdx != lastFirstManeuverIdx)
                || (currentFirstVer != lastFirstManeuverVer)
                || s.routeGeneration != lastFirstRouteGeneration
                || s.sourceRevision != lastFirstSourceRevision;
            if (primaryChanged) {
                // A distance gap may reuse only this maneuver's cached phase.
                // Invalidate before publishing, so failed sends/retries cannot
                // resurrect the previous slot, version or route's distance.
                clearDistanceToManeuverCache();
                inApproachZone = false;
                lastFirstManeuverIdx = firstIdx;
                lastFirstManeuverVer = currentFirstVer;
                lastFirstRouteGeneration = s.routeGeneration;
                lastFirstSourceRevision = s.sourceRevision;
            }
            boolean hasUsableDistance = (distM > 0);
            /* Treat arrival types as approach state even with distM==0 so their
             * maneuver-state transition remains Prepare rather than Follow. */
            boolean isArrival = isArrivalType(type0);
            boolean nowApproach = isArrival
                || (hasUsableDistance ? (distM <= prepareThreshold) : inApproachZone);
            boolean showFollowStraight = maneuver != ManeuverPresentation.NONE
                && (!showManeuver || (com.luka.carplay.connectivity.CarPlaySettingsUi.isRgiFarStraight()
                    && !nowApproach));
            if (showFollowStraight) maneuver = ManeuverPresentation.FOLLOW;
            boolean approachChanged = hasUsableDistance
                && (nowApproach != inApproachZone)
                && showManeuver && hasManeuverList;
            if (approachChanged) {
                int approachDirty = RouteGuidance.State.DIRTY_DIST_MAN
                       | RouteGuidance.State.DIRTY_LANE_GUIDANCE
                       | RouteGuidance.State.DIRTY_MANEUVER_TEXT
                       | RouteGuidance.State.DIRTY_MANEUVER_STATE
                       | RouteGuidance.State.DIRTY_MANEUVER_ICON;  /* BAP needs icon refresh for approach/follow */
                dirty |= approachDirty;
                // Keep the synthetic refresh pending if any output fails.
                // The next distance delta must retry geometry even though
                // inApproachZone already reflects this transition.
                s.markDirty(approachDirty);
                synchronized (this) {
                    rendererManeuverPending = true;
                }
                inApproachZone = nowApproach;
                Log.i(TAG, "Approach zone " + (nowApproach ? "ENTER" : "EXIT")
                    + " (dist=" + distM + "m, highway=" + isHighway
                    + ", prepThr=" + prepareThreshold + ", barDen=" + bargraphDenominatorM + ")");

                /* Lazy-start action blink: only spin the 600 ms blink loop
                 * while we're actually in the approach zone, where it drives
                 * the BAP+renderer bargraph pulse in lockstep.  Outside the
                 * zone the loop does nothing useful but its wakeups still
                 * contend with the cluster compositor and TCP traffic. */
                if (nowApproach) {
                    startActionBlinkThread();
                } else {
                    stopActionBlinkThread();
                }
            }

            /*
             * 1. Maneuver icons (FctID 23)
             */
            boolean descriptorSent = false;
            if ((dirty & crIconMask) != 0) {
                sendManeuvers(s, maneuver);
                descriptorSent = true;
            }

            /*
             * 2. Distance to maneuver (FctID 18)
             *
             * Distance is converted with native BAPDistanceFormatter rules.
             */
            if ((dirty & (RouteGuidance.State.DIRTY_DIST_MAN | crIconMask)) != 0) {
                boolean transientNoDistance = (distM <= 0)
                    && showManeuver
                    && !shouldClearManeuver
                    && !explicitClear
                    && hasManeuverList
                    && hasAnyManeuver;
                if (transientNoDistance) {
                    replayDistanceToManeuver();
                } else if (distM <= 0 || shouldClearManeuver) {
                    resetActionBlinkState();
                    sendDistanceToManeuverRaw(0, false, 0);
                } else {
                    boolean inAction = (bargraphDenominatorM > 0) && (distM <= bargraphDenominatorM);
                    boolean bargraphOn = false;
                    int bargraph = 0;
                    if (inAction) {
                        bargraphOn = true;
                        bargraph = (distM * 100) / bargraphDenominatorM;
                        if (bargraph < 0) bargraph = 0;
                        if (bargraph > 100) bargraph = 100;
                        if (bargraph < BARGRAPH_BLINK_PERCENT) {
                            /* A descriptor can open sync(1) even during blink.
                             * Include distance now. Ordinary progress can wait for the tick. */
                            if (descriptorSent) publishBlinkDistanceForManeuver(distM);
                        } else {
                            sendDistanceToManeuverRaw(distM, bargraphOn, bargraph);
                        }
                    } else {
                        /* Reset blink phase under `this` — the BAPActionBlink thread reads and
                         * toggles actionBlinkFull inside sendActionBlinkTick's synchronized(this).
                         * A bare write here (bus thread) races that toggle (lost update / stale
                         * read).  Keep the send OUTSIDE the lock to preserve this<distanceToManeuverLock. */
                        synchronized (this) {
                            actionBlinkFull = true;
                        }
                        sendDistanceToManeuverRaw(distM, bargraphOn, bargraph);
                    }
                }
            }

            /* 3. Complete the maneuver update with FctID 49. Alternate the
             * variant so stock sends ExitView even though its ID remains zero. */
            if (descriptorSent) sendExitView();

            /* 4. Status-bar route text across FctID 19 (CurrentPositionInfo) and FctID 20 (TurnToInfo).
             * Phase 0: FctID 20 carries next road/maneuver name (with SignPost) and native VC dot,
             * scrolling long names in FctID 20 while FctID 19 keeps the current-road fallback.
             * Phase 1: FctID 19 carries compact ETA duration (smallscreen) or arrival + duration
             * (fullscreen), and FctID 20 clears cleanly after FctID 19 settles on BAP-BCL. */
            int routeTextDirty = RouteGuidance.State.DIRTY_CURRENT_ROAD
                | RouteGuidance.State.DIRTY_MANEUVER_TEXT
                | RouteGuidance.State.DIRTY_MANEUVER_LIST
                | RouteGuidance.State.DIRTY_MANEUVER_ICON
                | RouteGuidance.State.DIRTY_MANEUVER_COUNT;
            if (infoPhase != 0) {
                routeTextDirty |= RouteGuidance.State.DIRTY_DIST_DEST
                    | RouteGuidance.State.DIRTY_TIME_REMAINING
                    | RouteGuidance.State.DIRTY_ETA;
            }
            if (!routeTextPublished || (dirty & routeTextDirty) != 0) {
                updateLatchedRouteText(s);
                publishRouteTextForMode();
            }

            /*
             * 5. Maneuver state (FctID 55) - for HUD
             */
            if ((dirty & (RouteGuidance.State.DIRTY_MANEUVER_STATE |
                          RouteGuidance.State.DIRTY_DIST_MAN | crIconMask)) != 0) {
                int bapState;
                if (maneuver == ManeuverPresentation.NONE) {
                    bapState = 0;
                } else if (showFollowStraight) {
                    bapState = 1;   /* Follow */
                } else if (hasUsableDistance && bargraphDenominatorM > 0 && distM <= bargraphDenominatorM) {
                    bapState = 4;   /* Action */
                } else {
                    bapState = 2;   /* Prepare */
                }
                appConnectorNavi.updateManeuverState(bapState);
            }

            /*
             * 6. Lane guidance (FctID 24)
             */
            int laneRecomputeMask = RouteGuidance.State.DIRTY_LANE_GUIDANCE
                | RouteGuidance.State.DIRTY_ROUTE_STATE
                | RouteGuidance.State.DIRTY_MANEUVER_LIST
                | RouteGuidance.State.DIRTY_MANEUVER_COUNT;
            if ((dirty & laneRecomputeMask) != 0) {
                /* Trust iOS's display intent — `laneGuidanceShowing` is the
                 * authoritative signal.  iOS sets it to 1 only when its own
                 * navigation manager (MNGuidanceManager._considerLaneGuidance)
                 * has decided to show lanes for the user, based on the lane
                 * event's startValidRouteCoordinate / endValidRouteCoordinate
                 * range.  This naturally covers:
                 *   - highway pre-positioning (shows 1-2 km early)
                 *   - active lane choice (right at the maneuver)
                 *   - hide on exit (showing→0 once past endValidRouteCoordinate)
                 * No `nowApproach` gate — that would override iOS's range. */
                boolean wantLaneGuidance = laneGuidanceVisible(s);
                if (wantLaneGuidance) {
                    sendLaneGuidance(s);
                } else {
                    appConnectorNavi.updateLaneGuidance(false, new CombiBAPNaviLaneGuidanceData[0]);
                }
            }

            /* 7. Distance to destination (FctID 21) */
            if ((dirty & RouteGuidance.State.DIRTY_DIST_DEST) != 0) {
                sendDistanceToDestinationRaw(s.distDestM, false);
            }

            /* 8. Time to destination (FctID 22) always remains absolute ETA.
             * The click presentation is separate text in FctID 19 only. */
            if ((dirty & (RouteGuidance.State.DIRTY_TIME_REMAINING |
                          RouteGuidance.State.DIRTY_ETA)) != 0) {
                publishTimeToDestinationForMode();
            }

            /* 9. Destination info (FctID 46) - via AppConnectorNavi */
            if ((dirty & RouteGuidance.State.DIRTY_DESTINATION) != 0) {
                String dest = (s.destination != null) ? s.destination : "";
                dest = limitUtf8(dest, 50);
                CombiBAPNaviDestination naviDest =
                    new CombiBAPNaviDestination("", "", dest, "", "", "", "");
                naviDest.setPOIInfo(255, dest);
                CombiBAPDestinationInfo destInfo = new CombiBAPDestinationInfo(naviDest);
                appConnectorNavi.updateDestinationInfo(destInfo);
            }

            /* 10. maneuver_render: the real maneuver stays visible at every
             * distance; approach state controls only arrow progress timing. */
            /* Non-blocking state advance.  READY/FRAME_READY also wakes RouteGuidance when no
             * further iOS RGI delta arrives (the cold-boot case). */
            if (!customRendererStarted && csRef != null) startCustomRenderer(true);

            if (rendererClient != null && customRendererStarted) {
                if (!refreshRendererViewport()) noteRendererSendResult(false);
                /* Link-loss → noteRendererSendResult drops the view; the retry above reconnects. */

                // Lanes have their own active event and visibility, just as
                // HUD FctID 24. They never refresh or transition the maneuver.
                if (lastCrLaneGuidance == null || (dirty & laneRecomputeMask) != 0) {
                    LaneGuidanceSnapshot lanes = rendererLaneGuidance(s, laneGuidanceVisible(s));
                    if (!lanes.same(lastCrLaneGuidance)) {
                        boolean ok = rendererClient.sendLaneGuidance(lanes);
                        lastCrLaneGuidance = ok ? lanes : null;
                        noteRendererSendResult(ok);
                    }
                }
                /* Check if rendered maneuver actually changed */
                boolean iconChanged = false;
                if ((dirty & crIconMask) != 0) {
                    if (maneuver != ManeuverPresentation.NONE) {
                        iconChanged = updateRendererIfChanged(s, bargraphDenominatorM, maneuver);
                    }
                }
                /* Maneuver packets carry initial progress. Replays and distance
                 * deltas reuse the exact last HUD phase after identity is accepted. */
                if (maneuver != ManeuverPresentation.NONE && !iconChanged && (approachChanged || (dirty &
                        (crIconMask | RouteGuidance.State.DIRTY_DIST_MAN)) != 0)) {
                    updateRendererProgress(s, bargraphDenominatorM);
                }
                updateRendererThen(s, maneuver);
            }

            // Enqueue failure is not a successful publication, even when a
            // later progress/lane command succeeded. Replay one shared snapshot.
            return rendererSendFailureSerial == failureSerial;

        } catch (Exception e) {
            Log.e(TAG, "update error", e);
            return false;
        }
    }

    /**
     * Authoritative permission for RouteGuidance to expose context 80:
     *  - the BAP startup transaction completed without throwing;
     *  - maneuver_render is the active custom renderer pipeline;
     *  - the current TCP peer acknowledged at least one eglSwapBuffers frame.
     */
    public boolean isPresentationReady() {
        RendererServer r = rendererClient;
        return bapSessionStarted && customRendererStarted && r != null && r.isFrameReady();
    }

    /** "Hidden" far-route option: set before the overlay closes, so the route-end shutdown keeps
     *  the status text, and stock keeps being gated off it. */
    public void setInfoOnly(boolean on) {
        infoOnly = on;
        if (on) com.luka.carplay.core.AltScreenNavStatusGate.setCurrentPositionInfoBlocked(true);
    }

    /** The hold ends without a reopen (route ended, Route Guidance off, session reset or stop):
     *  clear the CarPlay text and hand the status bar back to stock. No-op when not held. */
    public void releaseInfoOnly() {
        if (!infoOnly) return;
        infoOnly = false;
        clearPositionScroll();
        routeTextPublished = false;
        latchedPositionText = "";
        latchedTurnTo = "";
        latchedSignPost = "";
        infoPhase = 0;
        if (initialized) {
            try { appConnectorNavi.updateCurrentPositionInfo(""); } catch (Throwable t) { }
            try { appConnectorNavi.updateTurnToInfo("", ""); } catch (Throwable t) { }
        }
        com.luka.carplay.core.AltScreenNavStatusGate.setCurrentPositionInfoBlocked(false);
    }

    /** Status text only (FctID 19) while the overlay is closed: same builders as the open path,
     *  no maneuver, ETA widget or renderer output. Cheap when nothing text-relevant changed. */
    public boolean publishInfoOnly(RouteGuidance.State s, int phase) {
        if (!initialized || s == null) return false;
        try {
            int newPhase = (phase == 0) ? 0 : 1;
            boolean phaseChanged = newPhase != infoPhase;
            infoPhase = newPhase;
            if (phaseChanged) positionRestart = true;
            /* The close wiped these caches and the phone only resends them on change: seed from State. */
            cacheTravelInfo(s, RouteGuidance.State.DIRTY_ETA
                | RouteGuidance.State.DIRTY_TIME_REMAINING
                | RouteGuidance.State.DIRTY_DIST_DEST);
            int textDirty = RouteGuidance.State.DIRTY_CURRENT_ROAD
                | RouteGuidance.State.DIRTY_MANEUVER_TEXT
                | RouteGuidance.State.DIRTY_MANEUVER_LIST
                | RouteGuidance.State.DIRTY_MANEUVER_ICON
                | RouteGuidance.State.DIRTY_MANEUVER_COUNT;
            if (infoPhase != 0) {
                textDirty |= RouteGuidance.State.DIRTY_DIST_DEST
                    | RouteGuidance.State.DIRTY_TIME_REMAINING
                    | RouteGuidance.State.DIRTY_ETA;
            }
            if (!routeTextPublished || phaseChanged || (s.dirtyMask & textDirty) != 0) {
                updateLatchedRouteText(s);
                publishRouteTextForMode();
            }
            return true;
        } catch (Throwable t) {
            Log.w(TAG, "info-only publish failed: " + t);
            return false;
        }
    }

    /**
     * Immediate View/OK refresh, executed by RouteGuidance's serialized worker.
     * State and the explicit output caches survive ordinary delta clearing, so
     * this never waits for the next iOS route-guidance packet.
     */
    public boolean refreshInfoPresentation(RouteGuidance.State s, int phase) {
        infoPhase = (phase == 0) ? 0 : 1;
        positionRestart = true;
        if (!initialized || !bapSessionStarted || s == null) return false;
        try {
            cacheTravelInfo(s, s.dirtyMask);
            updateLatchedRouteText(s);
            publishRouteTextForMode();
            publishTimeToDestinationForMode();
            Log.i(TAG, "route-info phase=" + infoPhase + " applied view="
                + (com.luka.carplay.core.AltScreenModule.isSmallScreenViewArea() ? "smallscreen" : "fullscreen"));
            return true;
        } catch (Throwable t) {
            Log.w(TAG, "route-info refresh failed: " + t);
            return false;
        }
    }

    /** Refresh only real route-text caches; never store the phase-1 summary here. */
    private void updateLatchedRouteText(RouteGuidance.State s) {
        int idx = ManeuverPresentation.currentSlot(s);
        int version = idx >= 0 && s.mVer != null && idx < s.mVer.length ? s.mVer[idx] : -1;
        if (positionManeuverIndex != idx || positionManeuverVersion != version
                || positionRouteGeneration != s.routeGeneration) positionRestart = true;
        positionManeuverIndex = idx;
        positionManeuverVersion = version;
        positionRouteGeneration = s.routeGeneration;
        String turnTo = "";
        String signPost = "";
        if (idx >= 0) {
            if (s.mAfterRoad != null && idx < s.mAfterRoad.length) {
                turnTo = normalizeRouteText(keepLastColonPart(s.mAfterRoad[idx]));
            }
            if (turnTo.length() == 0 && s.mName != null && idx < s.mName.length) {
                turnTo = normalizeRouteText(s.mName[idx]);
            }
            if (s.mExitInfo != null && idx < s.mExitInfo.length) {
                signPost = normalizeRouteText(s.mExitInfo[idx]);
            }
        }

        /* Keep the full turnTo string un-truncated so turnToScroll can scroll long
         * street names within the 76-byte FctID 20 wire limit and FPK1's pixel budget. */
        latchedTurnTo = turnTo;
        latchedSignPost = fitUtf8Graphemes(signPost, SIGN_POST_MAX_BYTES);
        latchedPositionText = normalizeRouteText(s.currentRoad);
        positionPrefix = positionSuffix = "";
    }

    private static String fitUtf8Graphemes(String text, int maxBytes) {
        if (text == null || text.length() == 0) return "";
        String normalized = VCUnicode.nfc(text);
        int[] boundaries = VCUnicode.boundaries(normalized);
        int used = 0;
        int end = 0;
        for (int c = 0; c < boundaries.length - 1; c++) {
            int clusterBytes = 0;
            for (int i = boundaries[c]; i < boundaries[c + 1];) {
                int cp = VCUnicode.codePoint(normalized, i);
                clusterBytes += VCUnicode.bytes(cp);
                i += VCUnicode.chars(cp);
            }
            if (used + clusterBytes > maxBytes) break;
            used += clusterBytes;
            end = boundaries[c + 1];
        }
        return end == normalized.length() ? normalized : normalized.substring(0, end);
    }

    private void publishRouteTextForMode() {
        boolean smallScreen = com.luka.carplay.core.AltScreenModule.isSmallScreenViewArea();
        String summary = infoPhase == 0 ? "" : (smallScreen ? buildShortSummary() : buildTripSummary());
        boolean showingSummary = summary.length() > 0;
        String text = summary;
        String before = "", after = "";
        if (!showingSummary) {
            text = latchedPositionText;
            before = positionPrefix;
            after = positionSuffix;
        } else if (text.startsWith(ROUTE_TIME_PREFIX)) {
            before = ROUTE_TIME_PREFIX;
            text = text.substring(before.length());
        }
        if (text.length() == 0) text = ROUTE_TEXT_PENDING;
        boolean restart = positionRestart;
        boolean changed = positionScroll.configure(text, before, after, restart);
        /* Keep FctID 20 synchronized with the maneuver's turnTo/signPost during phase 0,
         * scrolling long turnTo names directly in FctID 20, and clear FctID 20 while showing
         * phase-1 ETA/duration because FPK1 updateNavStatusBar() ignores FctID 19 whenever
         * FctID 20 is non-empty. */
        String signPost = showingSummary ? "" : latchedSignPost;
        boolean useTurnToScroll = !showingSummary && latchedTurnTo.length() > 0;
        String turnTo;
        if (useTurnToScroll) {
            int budgetW = CurrentPositionScroll.WIDTH_64 - (infoOnly ? 0 : TURN_TO_DIST_RESERVE_64);
            if (signPost.length() > 0) {
                budgetW -= CurrentPositionScroll.measureWidth64(" | " + signPost);
            }
            if (budgetW < TURN_TO_MIN_WIDTH_64) budgetW = TURN_TO_MIN_WIDTH_64;
            boolean turnChanged = turnToScroll.configure(
                latchedTurnTo, "", "", restart, budgetW, TURN_TO_MAX_BYTES);
            changed |= turnChanged;
            if (turnChanged && (turnToScroll.missingGlyphs || turnToScroll.isFallback())) {
                Log.w(TAG, "TurnTo font coverage=" + !turnToScroll.missingGlyphs
                    + " oversized-cluster=" + turnToScroll.isFallback());
            }
            turnTo = turnToScroll.current();
        } else {
            if (turnToScrollActive) {
                turnToScroll.clear();
                changed = true;
            }
            turnTo = "";
        }
        turnToScrollActive = useTurnToScroll;
        desiredSignPost = signPost;
        positionScrollChanged |= changed;
        positionRestart = false;
        if (changed && (positionScroll.missingGlyphs || positionScroll.isFallback())) {
            Log.w(TAG, "CurrentPosition font coverage=" + !positionScroll.missingGlyphs
                + " oversized-cluster=" + positionScroll.isFallback());
        }
        String frame = positionScroll.current();
        boolean clearingTurnTo = turnTo.length() == 0 && signPost.length() == 0;
        boolean coveringTurnTo = turnTo.length() > 0;
        boolean wasTurnToNonEmpty = hasNonEmptyTurnToSent();
        boolean positionChanged = !frame.equals(lastPositionSent);
        boolean turnToChanged = !turnTo.equals(lastTurnToSent) || !signPost.equals(lastSignPostSent);
        boolean turnToDelivered = false;
        boolean positionDelivered = false;
        boolean deferredTurnToClear = false;
        boolean deferredPositionUpdate = false;
        try {
            if (clearingTurnTo) {
                /* Switching to FctID 19 (or staying in FctID 19).  Cancel any deferred
                 * background FctID 19 write from a previous phase-0 cover. */
                positionUpdatePending = false;
                /* Update FctID 19 first while non-empty FctID 20 still masks it on FPK1. */
                appConnectorNavi.updateCurrentPositionInfo(frame);
                long afterPosMs = System.currentTimeMillis();
                positionDelivered = true;
                if (positionChanged) {
                    lastPositionSent = frame;
                    positionSentAtMs = afterPosMs;
                }
                /* If FctID 20 is currently masking FctID 19 on the cluster AND FctID 19
                 * just changed (or is still settling in BAP-BCL / VC gss_ipc), defer the
                 * 2-byte FctID 20 clear so it cannot overtake multi-frame segmented FctID 19
                 * and flash the previous street name. */
                boolean needSettle = wasTurnToNonEmpty && (positionChanged
                    || turnToClearPending
                    || isRecentlyInFlight(positionSentAtMs, afterPosMs, 19));
                if (needSettle) {
                    if (positionChanged || !turnToClearPending) {
                        routeTextHandoffArmedAtMs = positionSentAtMs > 0L ? positionSentAtMs : afterPosMs;
                        routeTextHandoffAckAtMs = 0L;
                    }
                    routeTextHandoffRetryAtMs = 0L;
                    turnToClearPending = true;
                    deferredTurnToClear = true;
                    positionScrollChanged = true;
                } else {
                    appConnectorNavi.updateTurnToInfo("", "");
                    turnToDelivered = true;
                    lastTurnToSent = "";
                    lastSignPostSent = "";
                    turnToSentAtMs = System.currentTimeMillis();
                    turnToClearPending = false;
                    routeTextHandoffArmedAtMs = 0L;
                    routeTextHandoffAckAtMs = 0L;
                    routeTextHandoffRetryAtMs = 0L;
                }
            } else {
                /* Non-empty FctID 20 (or SignPost-only).  Cancel any deferred clear. */
                turnToClearPending = false;
                appConnectorNavi.updateTurnToInfo(turnTo, signPost);
                long afterTurnMs = System.currentTimeMillis();
                turnToDelivered = true;
                if (turnToChanged) {
                    lastTurnToSent = turnTo;
                    lastSignPostSent = signPost;
                    turnToSentAtMs = afterTurnMs;
                }
                /* Symmetrically, when FctID 20 just transitioned from empty -> non-empty
                 * TurnTo (covering FctID 19 on FPK1), defer a changed FctID 19 write until
                 * segmented FctID 20 has settled so a short current road cannot overtake a
                 * long TurnTo/SignPost and flash underneath. */
                boolean needCoverSettle = coveringTurnTo && positionChanged
                    && (!wasTurnToNonEmpty || positionUpdatePending);
                if (needCoverSettle) {
                    if (!wasTurnToNonEmpty || turnToChanged || !positionUpdatePending) {
                        routeTextHandoffArmedAtMs = turnToSentAtMs > 0L ? turnToSentAtMs : afterTurnMs;
                        routeTextHandoffAckAtMs = 0L;
                    }
                    routeTextHandoffRetryAtMs = 0L;
                    positionUpdatePending = true;
                    deferredPositionUpdate = true;
                    positionScrollChanged = true;
                } else {
                    positionUpdatePending = false;
                    routeTextHandoffArmedAtMs = 0L;
                    routeTextHandoffAckAtMs = 0L;
                    routeTextHandoffRetryAtMs = 0L;
                    appConnectorNavi.updateCurrentPositionInfo(frame);
                    positionDelivered = true;
                    if (positionChanged) {
                        lastPositionSent = frame;
                        positionSentAtMs = System.currentTimeMillis();
                    }
                }
            }
        } finally {
            boolean turnToOk = turnToDelivered || deferredTurnToClear;
            boolean positionOk = positionDelivered || deferredPositionUpdate;
            if (!(turnToOk && positionOk)) {
                long failNow = System.currentTimeMillis();
                positionScroll.failed(failNow);
                if (useTurnToScroll) turnToScroll.failed(failNow);
                if (!turnToOk && clearingTurnTo) {
                    turnToClearPending = true;
                    routeTextHandoffRetryAtMs = failNow + ROUTE_TEXT_HANDOFF_RETRY_MS;
                }
                routeTextRetryPending = true;
                positionScrollChanged = true;
            }
        }
        long sentNow = System.currentTimeMillis();
        if (!deferredTurnToClear && !deferredPositionUpdate) {
            positionScroll.sent(sentNow);
        }
        if (useTurnToScroll) turnToScroll.sent(sentNow);
        positionSendFailed = false;
        routeTextRetryPending = false;
        routeTextPublished = true;
    }

    private boolean hasNonEmptyTurnToSent() {
        return lastTurnToSent != null && lastTurnToSent.length() > 0;
    }

    private boolean hasPendingRouteTextHandoff() {
        return turnToClearPending || positionUpdatePending;
    }

    private de.audi.app.bap.fw.AbstractBAPModuleFSG resolveBapModuleFsg() {
        if (bapModuleFsgOwner != appConnectorNavi) {
            bapModuleFsgOwner = appConnectorNavi;
            bapModuleFsg = null;
            if (appConnectorNavi instanceof de.audi.app.combi.bap.AbstractCombiConnector) {
                try {
                    java.lang.reflect.Field f =
                        de.audi.app.combi.bap.AbstractCombiConnector.class.getDeclaredField("moduleFsg");
                    f.setAccessible(true);
                    Object v = f.get(appConnectorNavi);
                    if (v instanceof de.audi.app.bap.fw.AbstractBAPModuleFSG) {
                        bapModuleFsg = (de.audi.app.bap.fw.AbstractBAPModuleFSG) v;
                    }
                } catch (Throwable ignored) {
                    bapModuleFsg = null;
                }
            }
        }
        return bapModuleFsg;
    }

    private boolean isBapPropertyAcknowledged(int fctId) {
        de.audi.app.bap.fw.AbstractBAPModuleFSG module = resolveBapModuleFsg();
        if (module == null) return true;
        try {
            de.audi.app.bap.fw.functiontypes.BAPFunctionPropertyFSG prop =
                module.getBAPFunctionPropertyFSG(fctId);
            if (prop == null) return true;
            return prop.isStatusAcknowledged() && !prop.isStatusRequestTransmissionPending();
        } catch (Throwable ignored) {
            return true;
        }
    }

    private boolean isRecentlyInFlight(long sentAtMs, long now, int fctId) {
        if (sentAtMs <= 0L) return false;
        long elapsed = now - sentAtMs;
        if (elapsed < 0L) return false;
        if (elapsed < ROUTE_TEXT_HANDOFF_MIN_MS) return true;
        return elapsed < ROUTE_TEXT_HANDOFF_MAX_MS && !isBapPropertyAcknowledged(fctId);
    }

    private long handoffWaitMillis(long now) {
        if (!hasPendingRouteTextHandoff()) return -1L;
        if (routeTextHandoffRetryAtMs > 0L) {
            long retryWait = routeTextHandoffRetryAtMs - now;
            if (retryWait > ROUTE_TEXT_HANDOFF_RETRY_MS) {
                routeTextHandoffRetryAtMs = now + ROUTE_TEXT_HANDOFF_RETRY_MS;
                retryWait = ROUTE_TEXT_HANDOFF_RETRY_MS;
            }
            return retryWait > 0L ? retryWait : 0L;
        }
        if (routeTextHandoffArmedAtMs <= 0L) return 0L;
        long elapsed = now - routeTextHandoffArmedAtMs;
        if (elapsed < 0L) {
            routeTextHandoffArmedAtMs = now;
            routeTextHandoffAckAtMs = 0L;
            elapsed = 0L;
        }
        if (elapsed >= ROUTE_TEXT_HANDOFF_MAX_MS) return 0L;

        int waitFctId = turnToClearPending ? 19 : 20;
        long minRemain = ROUTE_TEXT_HANDOFF_MIN_MS - elapsed;
        long maxRemain = ROUTE_TEXT_HANDOFF_MAX_MS - elapsed;
        boolean hasFsg = resolveBapModuleFsg() != null;

        if (routeTextHandoffAckAtMs <= 0L) {
            if (hasFsg && elapsed < ROUTE_TEXT_HANDOFF_ACK_CHECK_MS) {
                return ROUTE_TEXT_HANDOFF_ACK_CHECK_MS - elapsed;
            }
            if (isBapPropertyAcknowledged(waitFctId)) {
                routeTextHandoffAckAtMs = now;
            } else {
                return ROUTE_TEXT_HANDOFF_POLL_MS < maxRemain ? ROUTE_TEXT_HANDOFF_POLL_MS : maxRemain;
            }
        }
        long postAckElapsed = now - routeTextHandoffAckAtMs;
        if (postAckElapsed < 0L) {
            routeTextHandoffAckAtMs = now;
            postAckElapsed = 0L;
        }
        long postAckRemain = ROUTE_TEXT_HANDOFF_POST_ACK_MS - postAckElapsed;
        long remain = minRemain > postAckRemain ? minRemain : postAckRemain;
        if (remain > maxRemain) remain = maxRemain;
        return remain > 0L ? remain : 0L;
    }

    private void clearPositionScroll() {
        positionScroll.clear();
        turnToScroll.clear();
        turnToScrollActive = false;
        lastPositionSent = null;
        lastTurnToSent = null;
        lastSignPostSent = "";
        desiredSignPost = "";
        turnToClearPending = false;
        positionUpdatePending = false;
        routeTextHandoffArmedAtMs = 0L;
        routeTextHandoffAckAtMs = 0L;
        routeTextHandoffRetryAtMs = 0L;
        positionSentAtMs = 0L;
        turnToSentAtMs = 0L;
        routeTextRetryPending = false;
        positionRestart = true;
        positionSendFailed = false;
        positionScrollChanged = true;
        positionManeuverIndex = positionManeuverVersion = -1;
        positionRouteGeneration = -1L;
        positionPrefix = positionSuffix = "";
    }

    /** Called under RouteGuidance's monitor, outside presentationLock. */
    void suspendPositionScroll() {
        positionRestart = true;
        routeTextPublished = false;
        if (!hasPendingRouteTextHandoff()) {
            routeTextRetryPending = false;
            lastPositionSent = null;
            lastTurnToSent = null;
            lastSignPostSent = "";
            positionSentAtMs = 0L;
            turnToSentAtMs = 0L;
        }
    }

    long routeTextHandoffWait(long now) {
        if (!(bapSessionStarted || infoOnly)) return -1L;
        return handoffWaitMillis(now);
    }

    /** Execute any due staged FctID 19 <-> FctID 20 handoff write once the
     *  preceding BAP property has settled.  Runs even when text scrolling is
     *  suspended (e.g. renderer reconnecting) so OK/View transitions never stall. */
    void tickRouteTextHandoff(long now) {
        if (!(bapSessionStarted || infoOnly)) return;
        if (!hasPendingRouteTextHandoff()) return;
        if (handoffWaitMillis(now) != 0L) return;
        if (turnToClearPending) {
            try {
                appConnectorNavi.updateTurnToInfo("", "");
                lastTurnToSent = "";
                lastSignPostSent = "";
                turnToSentAtMs = now;
                turnToClearPending = false;
                routeTextHandoffArmedAtMs = 0L;
                routeTextHandoffAckAtMs = 0L;
                routeTextHandoffRetryAtMs = 0L;
                positionScroll.sent(now);
                positionSendFailed = false;
                routeTextRetryPending = false;
                routeTextPublished = true;
            } catch (Throwable t) {
                routeTextHandoffRetryAtMs = now + ROUTE_TEXT_HANDOFF_RETRY_MS;
                routeTextRetryPending = true;
                if (!positionSendFailed) Log.w(TAG, "Deferred TurnTo clear retry: " + t);
                positionSendFailed = true;
            }
            return;
        }
        if (positionUpdatePending) {
            String posFrame = positionScroll.current();
            try {
                if (!posFrame.equals(lastPositionSent)) {
                    appConnectorNavi.updateCurrentPositionInfo(posFrame);
                    lastPositionSent = posFrame;
                    positionSentAtMs = now;
                }
                positionUpdatePending = false;
                routeTextHandoffArmedAtMs = 0L;
                routeTextHandoffAckAtMs = 0L;
                routeTextHandoffRetryAtMs = 0L;
                positionScroll.sent(now);
                positionSendFailed = false;
                routeTextRetryPending = false;
                routeTextPublished = true;
            } catch (Throwable t) {
                routeTextHandoffRetryAtMs = now + ROUTE_TEXT_HANDOFF_RETRY_MS;
                routeTextRetryPending = true;
                if (!positionSendFailed) Log.w(TAG, "Deferred CurrentPosition update retry: " + t);
                positionSendFailed = true;
            }
        }
    }

    long positionScrollWait(long now) {
        long handoffWait = routeTextHandoffWait(now);
        if (positionRestart || !(bapSessionStarted || infoOnly)
                || !(routeTextPublished || routeTextRetryPending)) return handoffWait;
        if (turnToClearPending) return handoffWait;
        long scrollWait = turnToScrollActive ? turnToScroll.waitMillis(now) : positionScroll.waitMillis(now);
        if (handoffWait < 0L) return scrollWait;
        if (scrollWait < 0L) return handoffWait;
        return handoffWait < scrollWait ? handoffWait : scrollWait;
    }

    boolean takePositionScrollChange() {
        boolean changed = positionScrollChanged;
        positionScrollChanged = false;
        return changed;
    }

    /** Tick only the active status-bar text channel (FctID 20 while turnTo is displayed,
     *  otherwise FctID 19). No FctID 22, renderer frame, icon, or BAP sync transaction here. */
    void tickPositionScroll(long now) {
        tickRouteTextHandoff(now);
        if (positionRestart || !(bapSessionStarted || infoOnly)
                || !(routeTextPublished || routeTextRetryPending)) return;
        if (turnToClearPending) return;
        if (turnToScrollActive) {
            String frame = turnToScroll.next(now);
            if (frame == null) return;
            try {
                if (!frame.equals(lastTurnToSent) || !desiredSignPost.equals(lastSignPostSent)) {
                    appConnectorNavi.updateTurnToInfo(frame, desiredSignPost);
                    lastTurnToSent = frame;
                    lastSignPostSent = desiredSignPost;
                    turnToSentAtMs = now;
                }
                if (routeTextRetryPending && !positionUpdatePending) {
                    String posFrame = positionScroll.current();
                    if (!posFrame.equals(lastPositionSent)) {
                        appConnectorNavi.updateCurrentPositionInfo(posFrame);
                        lastPositionSent = posFrame;
                        positionSentAtMs = now;
                    }
                    positionScroll.sent(now);
                }
                turnToScroll.sent(now);
                positionSendFailed = false;
                routeTextRetryPending = false;
                routeTextPublished = true;
            } catch (Throwable t) {
                turnToScroll.failed(now);
                if (!positionSendFailed) Log.w(TAG, "TurnTo scroll retry: " + t);
                positionSendFailed = true;
            }
            return;
        }
        String frame = positionScroll.next(now);
        if (frame == null) return;
        try {
            if (routeTextRetryPending && desiredSignPost.length() > 0
                    && (!"".equals(lastTurnToSent) || !desiredSignPost.equals(lastSignPostSent))) {
                appConnectorNavi.updateTurnToInfo("", desiredSignPost);
                lastTurnToSent = "";
                lastSignPostSent = desiredSignPost;
                turnToSentAtMs = now;
            }
            if (!frame.equals(lastPositionSent)) {
                appConnectorNavi.updateCurrentPositionInfo(frame);
                lastPositionSent = frame;
                positionSentAtMs = now;
            }
            if (turnToClearPending) {
                appConnectorNavi.updateTurnToInfo("", "");
                lastTurnToSent = "";
                lastSignPostSent = "";
                turnToSentAtMs = now;
                turnToClearPending = false;
                routeTextHandoffArmedAtMs = 0L;
                routeTextHandoffAckAtMs = 0L;
                routeTextHandoffRetryAtMs = 0L;
            }
            positionScroll.sent(now);
            positionSendFailed = false;
            routeTextRetryPending = false;
            routeTextPublished = true;
        } catch (Throwable t) {
            positionScroll.failed(now);
            if (!positionSendFailed) Log.w(TAG, "CurrentPosition scroll retry: " + t);
            positionSendFailed = true;
        }
    }

    private String buildTripSummary() {
        String arrival = formatArrivalForText(currentArrivalSeconds());
        String remaining = formatRemainingForText(currentRemainingSeconds());
        if (arrival.length() == 0) return remaining;
        return remaining.length() == 0 ? arrival : arrival + " | " + remaining;
    }

    private String buildShortSummary() {
        String remaining = formatRemainingForText(currentRemainingSeconds());
        if (remaining.length() > 0) return ROUTE_TIME_PREFIX + remaining;
        return formatArrivalForText(currentArrivalSeconds());
    }

    private void cacheTravelInfo(RouteGuidance.State s, int dirty) {
        if (s == null) return;
        if ((dirty & RouteGuidance.State.DIRTY_ETA) != 0) {
            lastEtaSeconds = s.etaSeconds;
        }
        if ((dirty & RouteGuidance.State.DIRTY_TIME_REMAINING) != 0) {
            // Preserve source-sample age across retries, reconnect and info-mode
            // refresh. Directly constructed/legacy states acquire a timestamp once.
            if (s.timeRemainingSeconds >= 0L && s.timeRemainingSampleSeconds < 0L)
                s.timeRemainingSampleSeconds = getUtcMillis() / 1000L;
            lastTimeRemainingSeconds = s.timeRemainingSeconds;
            lastTimeRemainingSampleSeconds = s.timeRemainingSampleSeconds;
        }
        if ((dirty & RouteGuidance.State.DIRTY_DIST_DEST) != 0) {
            lastDistanceToDestinationM = s.distDestM;
        }
    }

    private long currentRemainingSeconds() {
        long now = getUtcMillis() / 1000L;
        if (lastEtaSeconds >= 0L) {
            long remaining = lastEtaSeconds - now;
            return remaining > 0L ? remaining : 0L;
        }
        if (lastTimeRemainingSeconds < 0L) return -1L;
        long elapsed = lastTimeRemainingSampleSeconds >= 0L
            ? now - lastTimeRemainingSampleSeconds : 0L;
        if (elapsed < 0L) elapsed = 0L;
        long remaining = lastTimeRemainingSeconds - elapsed;
        return remaining > 0L ? remaining : 0L;
    }

    private long currentArrivalSeconds() {
        if (lastEtaSeconds >= 0L) return lastEtaSeconds;
        long remaining = currentRemainingSeconds();
        return remaining >= 0L ? (getUtcMillis() / 1000L) + remaining : -1L;
    }

    private void publishTimeToDestinationForMode() {
        int timeFormat = getHuNavigationTimeFormat();
        /* ALWAYS type 1, the absolute arrival clock.  The cluster has no widget for
         * timeInfoType 0: its whole distance-to-destination block in the VC is
         * NavFPK_DTD_{ArrivalTime,ArrivalTime_visible,Distance,Distance_Unit,Distance_visible}
         * - there is no remaining/duration field anywhere in gtf2.  Sending type 0 therefore
         * does not switch the display, it blanks it (ArrivalTime_visible goes false), which is
         * exactly what the smallscreen OK toggle used to do.  See
         * docs/cluster-and-rgi/KDK_GEOMETRY_AND_ANIMATION.md. */
        long timeVal = currentArrivalSeconds();
        if (timeVal < 0L) {
            appConnectorNavi.updateTimeToDestination(0, 0, -1);
            return;
        }
        /* JVM default TZ is UTC on MHI2Q. AppConnectorNavi converts a type-1
         * epoch with GregorianCalendar, so shift it to HU local time first. */
        timeVal = HuTime.convertUtcToLocalMs(timeVal * 1000L) / 1000L;
        appConnectorNavi.updateTimeToDestination(1, timeFormat, timeVal);
    }

    private static String formatArrivalForText(long utcSeconds) {
        if (utcSeconds < 0L) return "";
        long localMs = HuTime.convertUtcToLocalMs(utcSeconds * 1000L);
        java.util.GregorianCalendar cal = new java.util.GregorianCalendar();
        cal.setTimeInMillis(localMs);
        int hour = cal.get(java.util.Calendar.HOUR_OF_DAY);
        int minute = cal.get(java.util.Calendar.MINUTE);
        StringBuffer out = new StringBuffer(ROUTE_TIME_PREFIX);
        if (getHuNavigationTimeFormat() == 1) {
            boolean pm = hour >= 12;
            int hour12 = hour % 12;
            if (hour12 == 0) hour12 = 12;
            out.append(hour12).append(':');
            if (minute < 10) out.append('0');
            out.append(minute).append(pm ? " PM" : " AM");
        } else {
            if (hour < 10) out.append('0');
            out.append(hour).append(':');
            if (minute < 10) out.append('0');
            out.append(minute);
        }
        return out.toString();
    }

    /** Past an hour, plain minutes stop being readable at a glance -- a long trip showed
     *  "905 min". Split into hours and minutes, keeping the bare "45 min" form below the hour
     *  so short trips read exactly as before. StringBuffer, not String.format: this runs on
     *  Foundation Profile 1.1. */
    private static String formatRemainingForText(long seconds) {
        if (seconds < 0L) return "";
        long minutes = (seconds + 59L) / 60L;
        if (minutes < 60L) return String.valueOf(minutes) + " min";
        long rest = minutes % 60L;
        StringBuffer out = new StringBuffer();
        out.append(minutes / 60L).append(" h ");
        if (rest < 10L) out.append('0');
        out.append(rest).append(" min");
        return out.toString();
    }

    /** Advance the renderer handshake without waiting. Called by the presentation worker. */
    public boolean preparePresentation() {
        startCustomRenderer(true);
        return isPresentationReady();
    }

    /** Establish the session's renderer and prime its hidden surface before the first route. */
    void prewarmRenderer() {
        rendererPrewarming = csRef != null;
        continueRendererPrewarm();
    }

    void continueRendererPrewarm() {
        if (rendererPrewarming) startCustomRenderer(false);
    }

    /* ============================================================
     * Maneuver Sending (current maneuver only for VC/HUD)
     * ============================================================ */

    /**
     * Send FOLLOW_STREET descriptor.
     */
    private void sendFollowStreet() throws Exception {
        CombiBAPNaviManeuverDescriptor[] arr = new CombiBAPNaviManeuverDescriptor[1];
        arr[0] = createDescriptor(ManeuverMapper.FOLLOW_STREET, ManeuverMapper.DIR_STRAIGHT, 0, new byte[0]);
        appConnectorNavi.updateManeuverDescriptor(arr);
    }

    /**
     * Send NO_SYMBOL descriptor.
     */
    private void sendNoSymbol() throws Exception {
        CombiBAPNaviManeuverDescriptor[] arr = new CombiBAPNaviManeuverDescriptor[1];
        arr[0] = createDescriptor(0, 0, 0, new byte[0]);
        appConnectorNavi.updateManeuverDescriptor(arr);
    }

    /** The shared presentation is selected once in update(), before either output. */
    private void sendManeuvers(RouteGuidance.State s, ManeuverPresentation maneuver) throws Exception {
        int idx = maneuver.slot;
        int z = idx >= 0 ? s.mZLevel[idx] : 0;
        byte[] streets = idx >= 0 ? maneuverSideStreets(s, maneuver) : new byte[0];
        CombiBAPNaviManeuverDescriptor[] arr = new CombiBAPNaviManeuverDescriptor[] {
            createDescriptor(maneuver.main, maneuver.direction, z, streets)
        };
        ManeuverSemantics value = maneuver.semantics;
        if (value != null && (value.junctionInferred || value.roundaboutDeparture || value.exitNumber > 0
                || value.angleSource == ManeuverSemantics.ANGLE_DIRECTION_HINT)) {
            Log.i(TAG, "Maneuver stack=" + NavigationStack.forSource(s.sourceName).name
                + " type=" + value.type + " junction=" + value.junctionType
                + " inferred_junction=" + value.junctionInferred
                + " driving_side=" + value.drivingSide
                + " inferred_side=" + value.drivingSideInferred
                + " roundabout_departure=" + value.roundaboutDeparture
                + " angle=" + value.angle + " angle_source="
                + (value.angleSource == ManeuverSemantics.ANGLE_RECEIVED ? "received"
                    : value.angleSource == ManeuverSemantics.ANGLE_DIRECTION_HINT ? "direction_hint" : "unknown")
                + " exit_number=" + value.exitNumber
                + " geometry=" + (maneuver.schematic == null ? "source" : "ordinal_schematic")
                + (maneuver.schematic == null ? "" : " schematic_angle_half_degrees="
                    + maneuver.schematic.exitAngle));
        }
        appConnectorNavi.updateManeuverDescriptor(arr);
    }

    /* ============================================================
     * Lane Guidance (FctID 24)
     * ============================================================ */

    private static boolean laneGuidanceVisible(RouteGuidance.State s) {
        return s.laneGuidanceShowing == 1 && !(s.maneuverCount == 0 && s.routeState <= 0);
    }

    private static LaneGuidanceSnapshot rendererLaneGuidance(RouteGuidance.State s, boolean showing) {
        if (!showing) return LaneGuidanceSnapshot.HIDDEN;
        int slot = activeLaneSlot(s); // Same selection as HUD.
        boolean complete = slot >= 0 && slot < s.lgLaneComplete.length && s.lgLaneComplete[slot] == 1;
        return LaneGuidanceSnapshot.copy(s.laneGuidanceIndex, true, complete,
            laneCacheCountForSlot(s, slot), lanePositionsFor(s, slot), laneDirectionsFor(s, slot),
            laneStatusFor(s, slot), laneAnglesFor(s, slot));
    }

    private void sendLaneGuidance(RouteGuidance.State s) throws Exception {
        int idx = activeLaneSlot(s);
        int count = laneCacheCountForSlot(s, idx);

        if (count > 0) {
            sendRealLaneGuidance(s, idx, count);
        } else {
            appConnectorNavi.updateLaneGuidance(false, new CombiBAPNaviLaneGuidanceData[0]);
        }
    }

    private void sendRealLaneGuidance(RouteGuidance.State s, int idx, int count) throws Exception {
        int n = Math.min(count, 8);
        CombiBAPNaviLaneGuidanceData[] tmp = new CombiBAPNaviLaneGuidanceData[n];
        int out = 0;

        for (int i = 0; i < n; i++) {
            short lanePos = mapLanePosition(s, idx, i);
            short laneDir = mapLaneDirection(s, idx, i);
            if (!shouldEmitLane(s, idx, i, laneDir)) {
                continue;
            }
            byte[] laneSideStreets = mapLaneSideStreets(s, idx, i, laneDir);
            byte gi = mapGuidanceInfo(s, idx, i);
            tmp[out++] = new CombiBAPNaviLaneGuidanceData(
                lanePos, laneDir, laneSideStreets, (short) 0,
                (byte) 0, (byte) 0, (byte) 0, gi);
        }

        if (out <= 0) {
            appConnectorNavi.updateLaneGuidance(false, new CombiBAPNaviLaneGuidanceData[0]);
            return;
        }

        CombiBAPNaviLaneGuidanceData[] arr = tmp;
        if (out != n) {
            arr = new CombiBAPNaviLaneGuidanceData[out];
            for (int i = 0; i < out; i++) arr[i] = tmp[i];
        }

        appConnectorNavi.updateLaneGuidance(true, arr);
    }

    private static boolean hasLaneCacheForSlot(RouteGuidance.State s, int slot) {
        if (slot < 0) return false;
        return laneCacheCountForSlot(s, slot) > 0;
    }

    private static int laneCacheCountForSlot(RouteGuidance.State s, int slot) {
        if (slot < 0) return 0;
        int count = 0;
        if (s.lgLaneCount != null && slot < s.lgLaneCount.length) {
            count = s.lgLaneCount[slot];
            if (count >= 0) return count; // Explicit zero clears; old arrays are not a fallback.
        }
        if (count <= 0 && s.lgLaneDirections != null && slot < s.lgLaneDirections.length
            && s.lgLaneDirections[slot] != null) {
            count = s.lgLaneDirections[slot].length;
        }
        if (count <= 0 && s.lgLaneStatus != null && slot < s.lgLaneStatus.length
            && s.lgLaneStatus[slot] != null) {
            count = s.lgLaneStatus[slot].length;
        }
        return Math.max(count, 0);
    }

    private static int laneSlotForGuidanceIndex(RouteGuidance.State s, int guidanceIndex) {
        if (guidanceIndex < 0 || s.lgIndex == null) return -1;
        for (int i = 0; i < s.lgIndex.length; i++) {
            if (s.lgIndex[i] == guidanceIndex && hasLaneCacheForSlot(s, i)) {
                return i;
            }
        }
        return -1;
    }

    /* lg cache slots (C rgd_lane_slot_for_iap_index), never maneuver slots. */
    private static int[] lanePositionsFor(RouteGuidance.State s, int slot) {
        return hasLaneCacheForSlot(s, slot) ? s.lgLanePositions[slot] : null;
    }

    private static int[] laneDirectionsFor(RouteGuidance.State s, int slot) {
        return hasLaneCacheForSlot(s, slot) ? s.lgLaneDirections[slot] : null;
    }

    private static int[] laneStatusFor(RouteGuidance.State s, int slot) {
        return hasLaneCacheForSlot(s, slot) ? s.lgLaneStatus[slot] : null;
    }

    private static int[][] laneAnglesFor(RouteGuidance.State s, int slot) {
        return hasLaneCacheForSlot(s, slot) ? s.lgLaneAngles[slot] : null;
    }

    /*
     * The active lane event is purely 0x5201's currentLaneGuidanceIndex; 0x5204
     * events are iOS's precached window (CarKitNavigation sendLaneGuidances).
     * Its lg-cache slot is the one whose stored event id matches; a missing or
     * empty active event stays empty.
     */
    private static int activeLaneSlot(RouteGuidance.State s) {
        return laneSlotForGuidanceIndex(s, s.laneGuidanceIndex);
    }

    private static short mapLanePosition(RouteGuidance.State s, int manIdx, int laneIdx) {
        int[] pos = lanePositionsFor(s, manIdx);
        if (pos == null || laneIdx < 0 || laneIdx >= pos.length) {
            return (short) laneIdx;
        }
        int v = pos[laneIdx];
        if (v < 0 || v > 0x7FFF) return (short) laneIdx;
        return (short) v;
    }

    private static boolean hasLaneAnglesForLane(RouteGuidance.State s, int manIdx, int laneIdx) {
        int[][] lanes = laneAnglesFor(s, manIdx);
        if (lanes == null || laneIdx < 0 || laneIdx >= lanes.length) return false;
        int[] angles = lanes[laneIdx];
        return (angles != null && angles.length > 0);
    }

    private static boolean shouldEmitLane(RouteGuidance.State s, int manIdx, int laneIdx, short laneDir) {
        int[] dirs = laneDirectionsFor(s, manIdx);
        if (dirs == null || laneIdx < 0 || laneIdx >= dirs.length) return laneDir != (short)0xFF;
        int raw = dirs[laneIdx];

        if (raw == 1000 && !hasLaneAnglesForLane(s, manIdx, laneIdx)) return false;
        return laneDir != (short)0xFF;
    }

    private static final int[] LANE_DIR_NATIVE_ANGLES = {
        -180, -135, -90, -45, 0, 45, 90, 135, 180
    };
    private static final int[] LANE_DIR_NATIVE_CODES = {
        0x72, 0x60, 0x40, 0x20, 0x00, 0xE0, 0xC0, 0xA0, 0x92
    };

    private static int mapRawLaneValueToDirectionCode(int raw) {
        return mapRawLaneValueToDirectionCode(raw, false, 0);
    }

    private static int mapRawLaneValueToDirectionCode(int raw, boolean excludeOneNativeKey, int keyToExclude) {
        if (raw == 1000 || raw == -1000) return 0xFF; // Safety sentinels, never turn angles.
        if (raw < -180 || raw > 180) return 0xFF;

        int bestCode = 0;
        int bestDiff = 100000;
        for (int i = 0; i < LANE_DIR_NATIVE_ANGLES.length; i++) {
            int key = LANE_DIR_NATIVE_ANGLES[i];
            if (excludeOneNativeKey && key == keyToExclude) continue;
            int d = raw - key;
            if (d < 0) d = -d;
            if (d < bestDiff) {
                bestDiff = d;
                bestCode = LANE_DIR_NATIVE_CODES[i];
            }
        }
        return bestCode;
    }

    private static short mapLaneDirectionFromSentinel(RouteGuidance.State s, int manIdx, int laneIdx) {
        if (manIdx < 0) return (short) 0xFF;

        int[][] laneAngles = laneAnglesFor(s, manIdx);
        if (laneAngles != null && laneIdx >= 0 && laneIdx < laneAngles.length) {
            int[] angles = laneAngles[laneIdx];
            if (angles != null) for (int i = 0; i < angles.length; i++) {
                int direction = mapRawLaneValueToDirectionCode(angles[i]);
                if (direction != 0xFF) return (short)direction;
            }
        }
        return (short) 0xFF;
    }

    private static short mapLaneDirection(RouteGuidance.State s, int manIdx, int laneIdx) {
        int[] dirs = laneDirectionsFor(s, manIdx);
        if (dirs == null || laneIdx < 0 || laneIdx >= dirs.length)
            return mapLaneDirectionFromSentinel(s, manIdx, laneIdx);
        int raw = dirs[laneIdx];

        if (raw < -180 || raw > 180) {
            return mapLaneDirectionFromSentinel(s, manIdx, laneIdx);
        }

        return (short)(mapRawLaneValueToDirectionCode(raw) & 0xFF);
    }

    private static byte[] mapLaneSideStreets(RouteGuidance.State s, int manIdx, int laneIdx, short laneDirection) {
        if (manIdx < 0) return new byte[0];
        int[][] lanes = laneAnglesFor(s, manIdx);
        if (lanes == null || laneIdx < 0 || laneIdx >= lanes.length) return new byte[0];
        int[] angles = lanes[laneIdx];
        if (angles == null || angles.length == 0) return new byte[0];

        int primaryDir = laneDirection & 0xFF;
        int[] codes = new int[angles.length];
        int n = 0;
        for (int i = 0; i < angles.length; i++) {
            int code = mapRawLaneValueToDirectionCode(angles[i]) & 0xFF;
            if (code == 0xFF) continue;
            /* Skip angles that map to the same BAP direction as the primary --
             * they're not additional directions, just the same lane. */
            if (code == primaryDir) continue;

            boolean dup = false;
            for (int j = 0; j < n; j++) {
                if (codes[j] == code) {
                    dup = true;
                    break;
                }
            }
            if (!dup) codes[n++] = code;
        }
        if (n == 0) return new byte[0];

        for (int i = 1; i < n; i++) {
            int key = codes[i];
            int j = i - 1;
            while (j >= 0 && codes[j] > key) {
                codes[j + 1] = codes[j];
                j--;
            }
            codes[j + 1] = key;
        }

        byte[] out = new byte[n];
        for (int i = 0; i < n; i++) out[i] = (byte)(codes[i] & 0xFF);
        return out;
    }

    private static byte mapGuidanceInfo(RouteGuidance.State s, int manIdx, int laneIdx) {
        int[] primary = laneDirectionsFor(s, manIdx);
        // A fallback branch can describe the lane, but cannot become a
        // highlighted recommendation when its authoritative angle is unknown.
        if (primary == null || laneIdx < 0 || laneIdx >= primary.length
                || primary[laneIdx] < -180 || primary[laneIdx] > 180) return 0;
        int[] status = laneStatusFor(s, manIdx);
        if (status == null || laneIdx < 0 || laneIdx >= status.length) return 0;
        int v = status[laneIdx];
        if (v < 0 || v > 2) return 0;
        return (byte)v;
    }

    /**
     * Create a single CombiBAPNaviManeuverDescriptor.
     */
    private CombiBAPNaviManeuverDescriptor createDescriptor(int main, int dir, int zLevel, byte[] sideStreets) {
        int mappedMain = main;
        if (main == ManeuverMapper.PREPARE_TURN &&
            (dir == ManeuverMapper.DIR_STRAIGHT || dir == ManeuverMapper.DIR_LEFT)) {
            mappedMain = ManeuverMapper.CHANGE_LANE;
        }

        /* Direction is used as-is - ManeuverMapper.applyDsiNavBapDirectionOverride()
         * already handles per-type coarsening.  No second coarsening layer needed. */
        int mappedDir = dir;

        if (sideStreets == null) sideStreets = new byte[0];
        int mappedZ = (zLevel == 1 || zLevel == 2) ? zLevel : 0;
        return new CombiBAPNaviManeuverDescriptor(mappedMain, mappedDir, mappedZ, sideStreets);
    }

    /* ==============================================================
     * Custom Renderer Pipeline (maneuver_render)
     *
     * maneuver_render is owned by the CarPlay supervisor; Java does not spawn or kill it.
     * The renderer registers cluster displayable 98 via screen_manage_window and connects back
     * to our TCP server. Java only activates the cluster context + gfxAvailable and sends
     * CMD_MANEUVER packets. See docs/build-and-deploy/DEPLOY_AND_RELEASE.md.
     * ============================================================== */

    private volatile boolean customRendererStarted = false;
    private boolean rendererPrimed = false;

    /* Last maneuver state sent to renderer — only send CMD_MANEUVER when these change.
     * lastCrVer tracks the slot version so a new maneuver with identical type/angle
     * still triggers a push animation (e.g., consecutive left turns). */
    private LaneGuidanceSnapshot lastCrLaneGuidance;
    /* "Then" chip (#232): last chip the renderer accepted (null = unknown, resend). */
    private NextTurnPreview lastCrThen;
    private final NextTurnPreview.Tracker thenTracker = new NextTurnPreview.Tracker();
    private int lastCrIcon = -1;
    private int lastCrDirection = -99;
    private int lastCrExitAngle = -9999;
    private int lastCrDrivingSide = -1;
    private int lastCrVer = -1;
    private long lastCrRouteGeneration = -1L;
    private long lastCrSourceRevision = -1L;
    private boolean rendererManeuverPending; // guarded by this, also read by blink worker
    private int lastCrIdx = -1;
    private int[] lastCrJunctionAngles;
    private boolean lastCrSnapToRoad;
    private boolean lastCrFollowStraight;

    /* Link recovery: count consecutive renderer-side TCP send failures.  When the link to the
     * always-on renderer drops (it was re-exec'd by the framework, or lsd's link reset), drop
     * our view + re-activate on the next update.  We do NOT kill or spawn the process. */
    private int crConsecutiveSendFailures = 0;
    private volatile int rendererSendFailureSerial;
    private static final int CR_SEND_FAIL_THRESHOLD = 3;
    private boolean rendererPrewarming;
    private volatile boolean rendererPeerChanged;

    private synchronized boolean startCustomRenderer(boolean exposeSurface) {
        if (csRef == null) {
            return false;
        }
        try {
            /* Bind our TCP server (idempotent; listen socket persists across route stop/start
             * within a session).  The ALWAYS-ON maneuver_render service connects to it via its
             * own reconnect loop — we never launch or kill the process. */
            if (rendererClient == null) {
                rendererClient = new RendererServer();
                rendererClient.setStateListener(new RendererServer.StateListener() {
                    public void onRendererStateChanged(String reason) {
                        // READY for a new peer must prime that peer's surface.
                        if ("connected".equals(reason)) rendererPeerChanged = true;
                        notifyPresentationStateChanged("renderer-" + reason);
                    }
                });
            }
            if (!rendererClient.connect()) {
                Log.w(TAG, "CR: bind failed; renderer pipeline disabled");
                return false;
            }

            boolean peerChanged = rendererPeerChanged;
            if (peerChanged) {
                rendererPeerChanged = false;
                rendererPrimed = false;
            }
            /* If the current peer vanished/reconnected, withdraw the old presentation before
             * priming the replacement. All calls remain on RouteGuidance's worker/update path. */
            if (customRendererStarted && (peerChanged || !rendererClient.isFrameReady())) {
                forceGfxAvailable(false);
                customRendererStarted = false;
                rendererPrimed = false;
                notifyPresentationStateChanged("renderer-presentation-lost");
            }
            if (customRendererStarted) return true;
            if (!rendererClient.isReady()) return false;
            if (!exposeSurface && rendererClient.isFrameReady()) return true;
            if (!refreshRendererViewport()) return false;

            /* Paint a deterministic frame, but do not expose displayable 98 until the peer
             * acknowledges eglSwapBuffers with FRAME_READY. */
            if (!rendererPrimed) {
                lastCrLaneGuidance = null;
                lastCrThen = null;
                lastCrIcon = -1;
                lastCrDirection = -99;
                lastCrExitAngle = -9999;
                lastCrDrivingSide = -1;
                lastCrVer = -1;
                lastCrFollowStraight = false;
                /* A kept surface (route end, far gate) still holds the last card: hide it
                 * before the primer frame so the old pair's card never shows over the new
                 * route. Optional overlay: a failed hide is retried by the next update. */
                if (crThenMayShow && rendererClient.sendThen(NextTurnPreview.HIDDEN))
                    crThenMayShow = false;
                boolean sent = rendererClient.sendManeuver(
                    RendererMapper.ICON_APPROACH, 0, 0, 0, null, 0, 0, 1);
                noteRendererSendResult(sent);
                rendererPrimed = sent;
                if (!sent) return false;
            }
            if (!rendererClient.isFrameReady()) return false;
            if (!exposeSurface) return true;

            /* BAP route info state for HUD icons.  onStart() also forces this,
             * but renderer respawn can happen mid-route without onStart(). */
            forceClusterRouteInfoState(true);

            /* Set gfxAvailable so VC enters MAP mode for LVDS video.
             * Must be after our window owns displayable 98 (so the encoder
             * reads our buffer, not whatever native KDK composition lingered
             * on the cluster before). */
            forceGfxAvailable(true);

            customRendererStarted = true;
            Log.i(TAG, "CR: started");
            notifyPresentationStateChanged("renderer-presentation-ready");
            return true;
        } catch (Throwable t) {
            Log.w(TAG, "CR start failed: " + t.getClass().getName() + ": " + t.getMessage());
            return false;
        }
    }

    /**
     * Track renderer-send failures.  When the link to the always-on renderer drops (it was
     * re-exec'd by the framework, or lsd's link reset), drop our view so the update-path retry
     * reconnects + re-activates.  We do NOT kill or respawn the process — the framework owns it.
     */
    private synchronized void noteRendererSendResult(boolean ok) {
        if (ok) {
            crConsecutiveSendFailures = 0;
            return;
        }
        rendererSendFailureSerial++;
        notifyPresentationStateChanged("renderer-update-pending");
        crConsecutiveSendFailures++;
        if (!customRendererStarted) return;
        /* Ignore failures before the first successful connect (sock=null naturally fails). */
        if (rendererClient == null || !rendererClient.everConnected()) return;
        // A live socket with a full queue needs retry, not a disconnect that
        // would throw away accepted maneuvers and flicker an otherwise valid view.
        if (rendererClient.isConnected()) return;
        if (crConsecutiveSendFailures < CR_SEND_FAIL_THRESHOLD) return;

        Log.w(TAG, "CR: renderer link lost (" + CR_SEND_FAIL_THRESHOLD
                + " send fails) — dropping view, will reconnect on next update");
        try { if (rendererClient != null) rendererClient.disconnectClient(); } catch (Throwable t) { /* ignore */ }
        customRendererStarted = false;
        rendererPrimed = false;
        crConsecutiveSendFailures = 0;
        notifyPresentationStateChanged("renderer-send-failures");
    }

    private synchronized void stopCustomRenderer(boolean preserveSurface) {
        try {
            /* Stop feeding, but preserve the final surface while connected: VC controls
             * its disappearance via Fct44. A route end must not clear pixels during fade-out.
             * The always-on renderer/link is reused and re-primed on the next route. */
            lastCrLaneGuidance = null;
            lastCrThen = null;
            lastThenManeuver = null;
            thenTracker.reset();
            if (rendererClient != null && !preserveSurface) rendererClient.sendClear();
            forceGfxAvailable(false);
            customRendererStarted = false;
            rendererPrimed = false;
            Log.i(TAG, "CR: stopped (preserveSurface=" + preserveSurface + ")");
        } catch (Throwable t) {
            Log.w(TAG, "CR stop failed: " + t.getClass().getName() + ": " + t.getMessage());
        }
    }

    /**
     * "Then" chip (#232). Runs after the maneuver and progress so a fault here can never
     * delay or block them; any failure hides nothing and is retried on the next delta.
     */
    private void updateRendererThen(RouteGuidance.State s, ManeuverPresentation maneuver) {
        try {
            lastThenManeuver = maneuver;
            /* FOLLOW: the arrow is a far-straight stand-in, so "then" would skip a turn. */
            NextTurnPreview then = maneuver == ManeuverPresentation.NONE
                    || maneuver == ManeuverPresentation.FOLLOW
                ? NextTurnPreview.HIDDEN
                : thenTracker.update(s,
                    com.luka.carplay.connectivity.CarPlaySettingsUi.getNextTurnPreview(),
                    com.luka.carplay.core.CarPlayApp.vehicleSpeedCms(),
                    com.luka.carplay.core.CarPlayApp.trafficSpeedCms(), System.currentTimeMillis(),
                    isMetricDistanceUnits(), ManeuverPresentation.vehicleDrivingSide());
            if (then.same(lastCrThen)) return;
            /* Nothing to hide until a chip was sent: with the setting off (the
             * default) no CMD_THEN ever reaches the renderer. */
            if (!then.visible() && !crThenMayShow) { lastCrThen = then; return; }
            if (then.visible()) crThenMayShow = true;
            /* Optional overlay: a failed send retries on the next update and never
             * holds back maneuver delivery (no noteRendererSendResult). */
            boolean ok = rendererClient.sendThen(then);
            lastCrThen = ok ? then : null;
            if (ok && !then.visible()) crThenMayShow = false;
            if (ok && (lastLoggedThen == null || lastLoggedThen.state != then.state
                    || lastLoggedThen.kind != then.kind || lastLoggedThen.direction != then.direction)) {
                lastLoggedThen = then;
                Log.i(TAG, "CR " + then);
            }
        } catch (Throwable t) {
            lastCrThen = null;
            Log.w(TAG, "CR then failed: " + t.getClass().getName() + ": " + t.getMessage());
        }
    }
    private NextTurnPreview lastLoggedThen;
    /** Maneuver of the last renderer update; null until one, and after the renderer stops. */
    private ManeuverPresentation lastThenManeuver;
    static final long THEN_TICK_MS = 1000L;

    /**
     * Re-evaluate the chip without an iOS delta: stopping, moving off and the rolling
     * traffic speed change while the route data stands still. Called by the
     * RouteGuidance presentation worker under the route monitor, like update().
     * Returns the next wait in ms, or -1 while the setting is off and nothing is left to hide.
     * Turning the setting off mid-route hides a shown chip here, without waiting for the
     * next iOS delta; a failed hide is retried on the next tick.
     */
    public long tickRendererThen(RouteGuidance.State s) {
        boolean off = com.luka.carplay.connectivity.CarPlaySettingsUi.getNextTurnPreview() == NextTurnPreview.MODE_OFF;
        if (off && !crThenMayShow)
            return -1L;
        if (s == null || rendererClient == null || !customRendererStarted || lastThenManeuver == null)
            return -1L;
        updateRendererThen(s, lastThenManeuver);
        if (off && !crThenMayShow) return -1L;
        return THEN_TICK_MS;
    }
    /** The renderer may be showing a chip: set before any visible send, cleared by an accepted hide. */
    private boolean crThenMayShow;

    /** Refresh the screen-space overlay without changing the maneuver or blink state. */
    public boolean refreshRendererViewport() {
        if (rendererClient == null || !rendererClient.isReady()) return true;
        int[] area = com.luka.carplay.cluster.ClusterLayerController.maneuverViewport();
        // A cached viewport is not a new successful write. Do not let this
        // frequent no-op reset the maneuver/bargraph transport failure count.
        return rendererClient.sendVisibleArea(area[0], area[1], area[2], area[3]);
    }

    /** Send only changed maneuver geometry; viewport changes use their own command. */
    private synchronized boolean updateRendererIfChanged(RouteGuidance.State s, int bargraphDenominatorM,
                                                         ManeuverPresentation maneuver) {
        if (rendererClient == null || !customRendererStarted) return false;

        try {
            if (maneuver == ManeuverPresentation.NONE) return false;
            int firstIdx = maneuver.slot;
            boolean followStraight = !maneuver.hasManeuver();
            RendererMapper.Mapping mapped = RendererMapper.map(maneuver,
                firstIdx >= 0 ? s.mJunctionAngles[firstIdx] : null);
            int icon = mapped.icon;
            int direction = mapped.direction;
            int exitAngle = mapped.exitAngle;
            int drivingSide = mapped.drivingSide;
            int[] junctionAngles = mapped.junctionAngles;
            int ver = firstIdx >= 0 ? s.mVer[firstIdx] : -1;
            boolean sameGeometry = followStraight == lastCrFollowStraight
                && icon == lastCrIcon && direction == lastCrDirection
                && exitAngle == lastCrExitAngle && drivingSide == lastCrDrivingSide
                && mapped.snapToRoad == lastCrSnapToRoad
                && sameIntArray(junctionAngles, lastCrJunctionAngles);
            if (sameGeometry && (icon == RendererMapper.ICON_ARRIVED
                    || (firstIdx == lastCrIdx && ver == lastCrVer
                        && s.routeGeneration == lastCrRouteGeneration
                        && s.sourceRevision == lastCrSourceRevision))) {
                rendererManeuverPending = false;
                return false;
            }

            ManeuverProgress progress = rendererProgress(s, bargraphDenominatorM, true);

            int perspective = 1;  /* always 3D — 2D/3D switch disabled for now */

            boolean roadsOnly = !followStraight && !lastCrFollowStraight
                && icon == lastCrIcon && direction == lastCrDirection
                && exitAngle == lastCrExitAngle && drivingSide == lastCrDrivingSide
                && mapped.snapToRoad == lastCrSnapToRoad
                && firstIdx == lastCrIdx && ver == lastCrVer
                && s.routeGeneration == lastCrRouteGeneration
                && s.sourceRevision == lastCrSourceRevision;
            boolean ok = rendererClient.sendBapProgressManeuver(icon, direction, exitAngle,
                drivingSide, junctionAngles, progress.level, progress.mode(),
                perspective, roadsOnly, mapped.snapToRoad,
                progress.state);
            // Failed enqueue must remain eligible for retry with the same input.
            if (ok) {
                lastCrIcon = icon;
                lastCrDirection = direction;
                lastCrExitAngle = exitAngle;
                lastCrDrivingSide = drivingSide;
                lastCrVer = ver;
                lastCrRouteGeneration = s.routeGeneration;
                lastCrSourceRevision = s.sourceRevision;
                lastCrIdx = firstIdx;
                lastCrJunctionAngles = junctionAngles;
                lastCrSnapToRoad = mapped.snapToRoad;
                lastCrFollowStraight = followStraight;
                rendererManeuverPending = false;
            }
            noteRendererSendResult(ok);
            return ok;
        } catch (Throwable e) {
            Log.w(TAG, "CR update failed: " + e.getClass().getName() + ": " + e.getMessage());
            noteRendererSendResult(false);
            return false;
        }
    }

    private static final class ManeuverProgress {
        static final ManeuverProgress OFF = new ManeuverProgress(0, RendererServer.PROGRESS_OFF);
        final int level, state;
        ManeuverProgress(int level, int state) { this.level = level; this.state = state; }
        int mode() { return state == RendererServer.PROGRESS_OFF ? 0 : 1; }
    }

    /** Both geometry packets and progress-only packets use the HUD phase.
     * A transient distance gap replays that phase; primary identity changes
     * have already invalidated the cache in update(). */
    private ManeuverProgress rendererProgress(RouteGuidance.State s, int denominator, boolean initial) {
        int distance = s.distManeuverM;
        synchronized (distanceToManeuverLock) {
            if (hasLastDistM && (distance <= 0 || lastDistM == distance)) {
                return lastBarOn ? new ManeuverProgress(lastBar * 16 / 100, lastProgressState)
                    : ManeuverProgress.OFF;
            }
        }
        if (denominator > 0 && distance > 0 && distance <= denominator) {
            int percent = Math.min(100, (distance * 100) / denominator);
            // An initial geometry packet needs a snapshot. Subsequent uncached
            // blink updates wait for the worker that emits the HUD phase.
            if (percent < BARGRAPH_BLINK_PERCENT && !initial) return null;
            return new ManeuverProgress(percent * 16 / 100, RendererServer.PROGRESS_FILL);
        }
        return ManeuverProgress.OFF;
    }

    /** Update progress without starting a maneuver transition. */
    private synchronized void updateRendererProgress(RouteGuidance.State s, int bargraphDenominatorM) {
        if (rendererClient == null || !customRendererStarted || rendererManeuverPending) return;
        ManeuverProgress progress = rendererProgress(s, bargraphDenominatorM, false);
        if (progress != null)
            noteRendererSendResult(rendererClient.sendProgress(progress.level, progress.mode(), progress.state));
    }

    /**
     * Supply graphics-sink notifications only for MOST cluster maps.
     * MU1316 stores dataRate on ClusterViewMode, not KOMOService. The stock
     * updateDataRate callback updates both that cache and the output rate; it
     * must precede updateGfxState, which replays the cached rate when enabled.
     */
    private void forceGfxAvailable(boolean available) {
        if (!available && !gfxAvailableForced) return;
        /* KOMO gfxAvailable/dataRate gate the stock view modes only on a MOST cluster map
         * (Util.isClusterMapMOST).  On this FPK cluster (sysConst 541 == 2) the whole chain is a
         * no-op EXCEPT one side effect: ClusterViewMode.setDataRate -> refreshMapVisibility ->
         * showKombiMap(viewMode == 3), and viewMode is pinned at COMPASS on FPK, so every rate
         * change parked the stock kombi map in its hidden context (frozen ~10 fps, roller zoom
         * swallowed) until the VC re-sent MapViewAndOrientation on a tab switch - visible right
         * after a disconnect that followed a route (seen 2026-09-21).  Stock itself never calls
         * refreshMapVisibility on FPK (refreshViewMode returns early). */
        IFrameworkAccess fw = CarPlayApp.framework();
        if (fw == null || !de.audi.tghu.navi.app.util.Util.isClusterMapMOST(fw)) return;
        int desiredRate = available ? 2 : 0;
        try {
            if (komoService != null) {
                komoService.updateDataRate(desiredRate, 1);
                komoService.updateGfxState(available ? 1 : 0, 1);
            } else if (csRef != null) {
                // Preserve recovery when the service reference was not acquired.
                ClusterViewMode viewMode = csRef.getClusterViewMode();
                viewMode.setDataRate(desiredRate);
                viewMode.setGFXAvailable(available);
                csRef.setKOMODataRate(desiredRate);
            } else {
                return;
            }
            gfxAvailableForced = available;
            Log.i(TAG, "KOMO: gfxAvailable=" + available + " dataRate=" + desiredRate);
        } catch (Throwable t) {
            Log.w(TAG, "KOMO: graphics state update failed: " + t.getMessage());
        }
    }

    /* ============================================================
     * Utilities
     * ============================================================ */

    static long getUtcMillis() {
        try {
            IFrameworkAccess fw = CarPlayApp.framework();
            if (fw != null) {
                return fw.getUTCTime();
            }
        } catch (Exception e) {
            /* ignore */
        }
        return System.currentTimeMillis();
    }

    private static int getHuNavigationTimeFormat() {
        try {
            int v = DateMetric.timeFormat;
            int bap = (v == 11) ? 1 : 0;
            return bap;
        } catch (Throwable t) {
        }
        return 0;
    }

    /**
     * Send ExitView with toggling variant to force AppConnectorNavi to always
     * consider it "changed" (sendStatusIfChanged).  Without this toggle,
     * FctID 49 is skipped when variant+num match the previous send, causing
     * FSG sync(1) for {23,18,49} to stall and blocking descriptor delivery.
     */
    private void sendExitView() {
        exitViewNum = 0;
        exitViewSendCount++;
        int variant = (exitViewSendCount % 2 == 0) ? EXITVIEW_EU : EXITVIEW_NAR;
        appConnectorNavi.updateExitView(variant, exitViewNum);
    }

    private static String hexBytes(byte[] b) {
        if (b == null || b.length == 0) return "[]";
        StringBuffer sb = new StringBuffer("[");
        for (int i = 0; i < b.length; i++) {
            if (i > 0) sb.append(",");
            sb.append("0x");
            sb.append(Integer.toHexString(b[i] & 0xFF));
        }
        sb.append("]");
        return sb.toString();
    }

    private static String limitUtf8(String s, int maxBytes) {
        if (s == null) return "";
        if (maxBytes <= 0) return "";
        try {
            byte[] b = s.getBytes("UTF-8");
            if (b.length <= maxBytes) return s;
            int lo = 0;
            int hi = s.length();
            while (lo < hi) {
                int mid = (lo + hi + 1) / 2;
                byte[] bm = s.substring(0, mid).getBytes("UTF-8");
                if (bm.length <= maxBytes) {
                    lo = mid;
                } else {
                    hi = mid - 1;
                }
            }
            /* A substring ending between a surrogate pair encodes a replacement
             * character. Keep the actual Unicode scalar intact at the limit. */
            if (lo > 0 && lo < s.length()
                    && s.charAt(lo - 1) >= '\uD800' && s.charAt(lo - 1) <= '\uDBFF'
                    && s.charAt(lo) >= '\uDC00' && s.charAt(lo) <= '\uDFFF') lo--;
            return s.substring(0, lo);
        } catch (Exception e) {
            if (s.length() <= maxBytes) return s;
            return s.substring(0, maxBytes);
        }
    }

    /** Collapse transport whitespace while preserving the user's Unicode text. */
    private static String normalizeRouteText(String value) {
        if (value == null || value.length() == 0) return "";
        StringBuffer out = new StringBuffer(value.length());
        boolean pendingSpace = false;
        for (int i = 0; i < value.length(); i++) {
            char c = value.charAt(i);
            if (c < 0x20 || Character.isWhitespace(c)) {
                pendingSpace = out.length() > 0;
            } else {
                if (pendingSpace) out.append(' ');
                out.append(c);
                pendingSpace = false;
            }
        }
        return out.toString();
    }

    private static String keepLastColonPart(String v) {
        if (v == null) return "";
        int pos = v.lastIndexOf(':');
        if (pos >= 0 && pos + 1 < v.length()) {
            String tail = v.substring(pos + 1).trim();
            if (tail.length() > 0) return tail;
        }
        return v;
    }

    private static byte[] maneuverSideStreets(RouteGuidance.State s, ManeuverPresentation maneuver) {
        if (maneuver.schematic != null) return maneuver.schematic.sideStreets;
        int idx = maneuver.slot;
        ManeuverSemantics value = maneuver.semantics;
        if (maneuver.main == ManeuverMapper.NO_INFO || maneuver.main == ManeuverMapper.NO_SYMBOL
                || value.angleSource == ManeuverSemantics.ANGLE_DIRECTION_HINT) return new byte[0];
        int angle = s.mExitAngle[idx];
        if (angle == -1 && !ManeuverPresentation.anglePresent(s, idx)) angle = 1000;
        return SideStreets.calcSideStreetsBytes(value.mappingType(), value.junctionType, value.drivingSide,
            s.mJunctionAngles[idx], angle);
    }

    private static boolean sameIntArray(int[] a, int[] b) {
        if (a == b) return true;
        if (a == null || b == null || a.length != b.length) return false;
        for (int i = 0; i < a.length; i++) if (a[i] != b[i]) return false;
        return true;
    }

    /** Classify the maneuver in {@code slot} as highway vs city using step length with type fallback. */
    static boolean isHighwayStep(RouteGuidance.State s, int slot) {
        int type0 = slot >= 0 ? s.mType[slot] : -1;
        int rawStepM = (slot >= 0 && s.mDistance != null && slot < s.mDistance.length)
            ? s.mDistance[slot] : -1;
        if (rawStepM > 0) {
            return rawStepM > HIGHWAY_STEP_THRESHOLD_M;
        }
        return (type0 >= 0) && ManeuverMapper.isHighwayManeuver(type0);
    }

    /** Prepare / reveal distance (m) for the maneuver in {@code slot}, unified across Follow and Hidden. */
    static int prepareThresholdM(RouteGuidance.State s, int slot) {
        int timing = com.luka.carplay.connectivity.CarPlaySettingsUi.getRgiFarTiming();
        if (timing < 0 || timing >= CITY_THRESHOLDS_M.length) {
            timing = com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_FAR_TIMING_DEFAULT;
        }
        return isHighwayStep(s, slot) ? HIGHWAY_THRESHOLDS_M[timing] : CITY_THRESHOLDS_M[timing];
    }

    static boolean isArrivalType(int type) {
        return type == ManeuverMapper.MT_ARRIVE_END_OF_NAVIGATION
            || type == ManeuverMapper.MT_ARRIVE_AT_DESTINATION
            || type == ManeuverMapper.MT_ARRIVE_END_OF_DIRECTIONS
            || type == ManeuverMapper.MT_ARRIVE_DESTINATION_LEFT
            || type == ManeuverMapper.MT_ARRIVE_DESTINATION_RIGHT;
    }

    /**
     * "Hidden" far-route option: true while the cluster overlay should stay closed. Uses the
     * unified {@link #prepareThresholdM} rule; once open it closes again only past that limit
     * plus {@link #FAR_HIDE_HYSTERESIS_M}. Arrivals and unknown distances (<= 0) count as near.
     */
    static boolean isBeyondRevealDistance(RouteGuidance.State s, boolean currentlyOpen) {
        int distM = s.distManeuverM;
        if (distM <= 0) return false;
        int slot = ManeuverPresentation.resolve(s, true).slot;
        if (slot >= 0 && isArrivalType(s.mType[slot])) return false;
        int limit = prepareThresholdM(s, slot);
        return distM > (currentlyOpen ? limit + FAR_HIDE_HYSTERESIS_M : limit);
    }

    private static int getBargraphDenominatorM(RouteGuidance.State s, int manIdx, int prepareThresholdM) {
        if (manIdx < 0 || s == null || s.mDistance == null || manIdx >= s.mDistance.length) {
            return -1;
        }
        int policyCap = (prepareThresholdM * BARGRAPH_ACTION_PERCENT_OF_PREPARE) / 100;
        if (policyCap <= 0) return -1;
        int denominator = s.mDistance[manIdx];
        /*
         * Step length is CPManeuver.initialDistance, derived from
         * initialTravelEstimates.distanceRemaining.  Third-party nav apps that
         * never set initialTravelEstimates (Google Maps) omit iAP2 TLV 0x0005
         * entirely, so mDistance stays -1 and the bargraph used to be dead for
         * the whole route.  Unknown step length -> run the bargraph over the
         * policy cap, same window the capped case uses.
         */
        if (denominator <= 0 || denominator > policyCap) {
            return policyCap;
        }
        return denominator;
    }
}
