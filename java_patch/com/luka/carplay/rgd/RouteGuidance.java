/*
 * CarPlay Route Guidance Module
 *
 * Subscribes to EVT_RGD_UPDATE on CarplayBus, parses route state,
 * sends to BAP cluster.
 *
 * Payload is text in key:type:value format carried over into the bus
 * for minimal consumer churn:
 *   @routeguidance
 *   route_state:n:<0-6>
 *   dist_maneuver_m:n:<meters>
 *   m0_type:n:<maneuver type>
 *   ...
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
package com.luka.carplay.rgd;

import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.framework.Log;

public class RouteGuidance implements CarplayBus.Listener {

    private static final String TAG = "RouteGuidance";
    private static final int MAX_MANEUVERS = 32;
    /*
     * RouteGuidanceState values verified from MHI3 dio_manager:
     * 0=NO_ROUTE_SET, 1=ROUTE_SET, 2=ARRIVED, 3=LOADING, 4=LOCATING, 5=REROUTING, 6=PROCEED_TO_ROUTE
     */
    private static final int ROUTE_STATE_NO_ROUTE_SET = 0;
    private static final int ROUTE_STATE_ROUTE_SET = 1;
    private static final int ROUTE_STATE_REROUTING = 5;
    /* MHI3 accepts every maneuver update while routeGuidanceState == 5; that rule
     * lives in the hook (rgd_hook.c, RGD_STATE_REROUTING), not here. */

    /* State */
    private static volatile RouteGuidance activeInstance;
    private BAPBridge bap;
    private volatile boolean running;
    private boolean rgActive = false;
    /* Separate from rgActive: route intent/BAP ownership may already be active while ctx 81 is
     * still held.  It flips only after BAP update + maneuver renderer FRAME_READY. */
    private boolean presentationConfirmed = false;
    /* One WARN per pending episode; the retry runs on every RG update. */
    private boolean bapStartPendingLogged = false;
    private boolean hasRouteUpdate = false;
    private boolean routeWantsActive = false;
    /* "Hidden" far-route option: the overlay is closed because the next maneuver is far, not
     * because the route ended. Keeps distance updates re-checking activation until it reopens. */
    private boolean closedByFarGate = false;

    /* Renderer readiness is independent of iOS RGI deltas. A tiny dedicated worker advances
     * the cached presentation state on READY/FRAME_READY/death and on a bounded retry tick. */
    private final Object presentationLock = new Object();
    private Thread presentationThread;
    private boolean presentationWake;
    private boolean presentationDrivePending;
    private boolean infoPresentationRefreshPending;
    private boolean rendererViewportRefreshPending;
    /* Guarded by presentationLock. View, route end and the auto-return write the
     * default phase (CarPlay settings: road info 0 or arrival time 1); the steering-
     * wheel encoder press toggles it. The worker is the sole BAP publisher. */
    private int desiredInfoPhase;
    private long infoReturnDeadline;
    private int presentationGeneration;
    private static final long PRESENTATION_RETRY_MS = 500L;
    /* How long the phase picked with OK stays before the default returns. */
    private static final long INFO_HOLD_SHORT_MS = 20000L;
    private static final long INFO_HOLD_LONG_MS = 60000L;

    private final com.luka.carplay.core.AltScreenModule.ViewAreaModeListener viewAreaModeListener =
        new com.luka.carplay.core.AltScreenModule.ViewAreaModeListener() {
            public void onViewAreaModeChanged(int mode) {
                requestViewAreaRefresh(mode);
            }
        };

    private final com.luka.carplay.core.AltScreenModule.InfoModeListener infoModeListener =
        new com.luka.carplay.core.AltScreenModule.InfoModeListener() {
            public void onInfoModeToggle() {
                requestInfoModeToggle();
            }
        };

    private final com.luka.carplay.cluster.ClusterLayerController.ViewportListener viewportListener =
        new com.luka.carplay.cluster.ClusterLayerController.ViewportListener() {
            public void onManeuverViewportChanged() {
                synchronized (presentationLock) {
                    if (!running) return;
                    rendererViewportRefreshPending = true;
                    presentationWake = true;
                    presentationLock.notifyAll();
                }
            }
        };

    private final BAPBridge.PresentationListener bapPresentationListener =
        new BAPBridge.PresentationListener() {
            public void onPresentationStateChanged(String reason) {
                requestPresentationCheck(reason);
            }
        };

    /* Parsed state (reused to avoid allocations) */
    private State state = new State();

    /* ============================================================
     * State Container
     * ============================================================ */

    public static class State {
        /* Dirty flags (top-level) */
        public static final int DIRTY_ROUTE_STATE      = 1 << 0;
        public static final int DIRTY_MANEUVER_STATE   = 1 << 1;
        public static final int DIRTY_MANEUVER_COUNT   = 1 << 2;
        public static final int DIRTY_MANEUVER_LIST    = 1 << 3;
        public static final int DIRTY_DIST_DEST        = 1 << 4;
        public static final int DIRTY_DIST_MAN         = 1 << 7;
        public static final int DIRTY_ETA              = 1 << 10;
        public static final int DIRTY_TIME_REMAINING   = 1 << 11;
        public static final int DIRTY_CURRENT_ROAD     = 1 << 12;
        public static final int DIRTY_DESTINATION      = 1 << 13;
        public static final int DIRTY_DISCONNECT       = 1 << 14;
        public static final int DIRTY_MANEUVER_ICON    = 1 << 15;
        public static final int DIRTY_MANEUVER_TEXT    = 1 << 16;
        public static final int DIRTY_VISIBLE_IN_APP   = 1 << 17;
        public static final int DIRTY_SOURCE_SUPPORTS_RG = 1 << 20;
        public static final int DIRTY_LANE_GUIDANCE    = 1 << 21;

        /* Per-maneuver dirty */
        public static final int MAN_DIR_ICON = 1;
        public static final int MAN_DIR_TEXT = 2;

        public int dirtyMask = 0;
        public int[] mDirty = new int[MAX_MANEUVERS];

        /* Route */
        public int routeState = -1;
        public long routeGeneration = -1L;
        public int maneuverState = -1;
        public int maneuverCount = 0;
        public int[] maneuverOrder = null;
        public int visibleInApp = -1;
        public int sourceSupportsRg = -1;
        public String sourceName = null;
        String appleLocalizedKey = null;
        boolean loadingSourceExplicit = false;
        public long sourceRevision = 0L;
        public int laneGuidanceShowing = -1;
        public int laneGuidanceIndex = -1;

        /* Distance to destination */
        public int distDestM = -1;

        /* Distance to maneuver */
        public int distManeuverM = -1;

        /* Time */
        public int etaSeconds = -1;
        public long timeRemainingSeconds = -1;
        public long timeRemainingSampleSeconds = -1L;

        /* Roads */
        public String currentRoad = null;
        public String destination = null;

        /* Disconnect reason */
        public String disconnectReason = null;

        /* Maneuvers */
        public int[] mType = new int[MAX_MANEUVERS];
        public int[] mTurnAngle = new int[MAX_MANEUVERS];
        /* Distinguish a received -1 degree value from the legacy empty-slot -1. */
        public boolean[] mTurnAnglePresent = new boolean[MAX_MANEUVERS];
        /* Z-LevelGuidance: 0=none, 1=up, 2=down, -1=unknown */
        public int[] mZLevel = new int[MAX_MANEUVERS];
        public int[] mJunctionType = new int[MAX_MANEUVERS];
        public int[] mDrivingSide = new int[MAX_MANEUVERS];
        public int[] mDistance = new int[MAX_MANEUVERS];
        public String[] mName = new String[MAX_MANEUVERS];
        public String[] mAfterRoad = new String[MAX_MANEUVERS];
        public String[] mExitInfo = new String[MAX_MANEUVERS];
        public int[][] mJunctionAngles = new int[MAX_MANEUVERS][];
        /*
         * Junction element exit angle in degrees.
         * MHI3 dio_manager uses sentinel 1000 when the field is missing.
         */
        public int[] mExitAngle = new int[MAX_MANEUVERS];
        /* Slot version: bumps in C hook when a different iOS maneuver is assigned to a slot.
         * Detects maneuver transitions even when type/angles are identical. */
        public int[] mVer = new int[MAX_MANEUVERS];

        /*
         * Lane-guidance cache keyed by iOS composedGuidanceEventIndex.
         * These lg* arrays are separate from maneuver slots: CarPlay can send
         * lane event 0 while maneuver slot 0 currently belongs to iOS
         * maneuver 2 after reconnect/reroute.
         */
        public int[] lgIndex = new int[MAX_MANEUVERS];
        public int[][] lgLanePositions = new int[MAX_MANEUVERS][];
        public int[] lgLaneCount = new int[MAX_MANEUVERS];
        public int[] lgLaneComplete = new int[MAX_MANEUVERS];
        public int[][] lgLaneDirections = new int[MAX_MANEUVERS][];
        public int[][] lgLaneStatus = new int[MAX_MANEUVERS][];
        public int[][][] lgLaneAngles = new int[MAX_MANEUVERS][][];

        public State() {
            reset();
        }

        public void reset() {
            routeState = -1;
            routeGeneration = -1L;
            maneuverState = -1;
            maneuverCount = 0;
            maneuverOrder = null;
            distDestM = -1;
            distManeuverM = -1;
            etaSeconds = -1;
            timeRemainingSeconds = -1;
            timeRemainingSampleSeconds = -1L;
            currentRoad = null;
            destination = null;
            disconnectReason = null;
            visibleInApp = -1;
            sourceSupportsRg = -1;
            sourceName = null;
            appleLocalizedKey = null;
            loadingSourceExplicit = false;
            sourceRevision = 0L;
            laneGuidanceShowing = -1;
            laneGuidanceIndex = -1;
            clearAllManeuverSlots();
            clearDirty();
        }

        /* Reset per-maneuver and per-lane-cache arrays to their initial
         * empty values without touching dirty flags or top-level fields.
         * Shared between full reset() and the source_supports_rg=0
         * hard-clear path in parse(). */
        public void clearAllManeuverSlots() {
            for (int i = 0; i < MAX_MANEUVERS; i++) {
                clearManeuverSlot(i);
                lgIndex[i] = -1;
                lgLanePositions[i] = null;
                lgLaneCount[i] = -1;
                lgLaneComplete[i] = -1;
                lgLaneDirections[i] = null;
                lgLaneStatus[i] = null;
                lgLaneAngles[i] = null;
            }
        }

        /** Route content cannot cross a native generation or a named source
         * boundary. Session authority is updated separately by route fields. */
        void clearRouteContent() {
            clearAllManeuverSlots();
            maneuverState = -1;
            maneuverOrder = null;
            maneuverCount = 0;
            distManeuverM = -1;
            distDestM = -1;
            etaSeconds = -1;
            timeRemainingSeconds = -1;
            timeRemainingSampleSeconds = -1L;
            currentRoad = null;
            destination = null;
            laneGuidanceShowing = -1;
            laneGuidanceIndex = -1;
            markAllDirtyForReplay();
        }

        /** Reset a reassigned maneuver without touching independent lane events. */
        public void clearManeuverSlot(int i) {
            mType[i] = -1;
            mTurnAngle[i] = -1;
            mTurnAnglePresent[i] = false;
            mZLevel[i] = -1;
            mJunctionType[i] = -1;
            mDrivingSide[i] = -1;
            mDistance[i] = -1;
            mName[i] = null;
            mAfterRoad[i] = null;
            mExitInfo[i] = null;
            mJunctionAngles[i] = null;
            mExitAngle[i] = 1000;
            mVer[i] = -1;
        }

        public void clearDirty() {
            dirtyMask = 0;
            for (int i = 0; i < MAX_MANEUVERS; i++) {
                mDirty[i] = 0;
            }
        }

        public void markDirty(int flag) {
            dirtyMask |= flag;
        }

        public void markManeuverDirty(int idx, int flag) {
            if (idx < 0 || idx >= MAX_MANEUVERS) return;
            mDirty[idx] |= flag;
            if ((flag & MAN_DIR_ICON) != 0) dirtyMask |= DIRTY_MANEUVER_ICON;
            if ((flag & MAN_DIR_TEXT) != 0) dirtyMask |= DIRTY_MANEUVER_TEXT;
        }

        /** Re-publish the cached full snapshot after a late renderer connection/restart. */
        public void markAllDirtyForReplay() {
            dirtyMask |= DIRTY_ROUTE_STATE | DIRTY_MANEUVER_STATE | DIRTY_MANEUVER_COUNT
                | DIRTY_MANEUVER_LIST | DIRTY_DIST_DEST | DIRTY_DIST_MAN | DIRTY_ETA
                | DIRTY_TIME_REMAINING | DIRTY_CURRENT_ROAD | DIRTY_DESTINATION
                | DIRTY_MANEUVER_ICON | DIRTY_MANEUVER_TEXT | DIRTY_VISIBLE_IN_APP
                | DIRTY_SOURCE_SUPPORTS_RG | DIRTY_LANE_GUIDANCE;
            for (int i = 0; i < MAX_MANEUVERS; i++) {
                mDirty[i] |= MAN_DIR_ICON | MAN_DIR_TEXT;
            }
        }

    }

    /* ============================================================
     * Lifecycle
     * ============================================================ */

    /**
     * Initialize with BAP service.
     */
    public boolean init(Object naviService) {
        bap = new BAPBridge();
        if (!bap.init(naviService)) {
            Log.e(TAG, "BAPBridge init failed");
            bap = null;
            return false;
        }
        bap.setPresentationListener(bapPresentationListener);
        com.luka.carplay.core.AltScreenModule.setViewAreaModeListener(viewAreaModeListener);
        com.luka.carplay.core.AltScreenModule.setInfoModeListener(infoModeListener);
        com.luka.carplay.cluster.ClusterLayerController.setViewportListener(viewportListener);

        Log.i(TAG, "Initialized");
        return true;
    }

    /**
     * Start route guidance.
     */
    public void start() {
        if (running) return;
        activeInstance = this;
        synchronized (this) {
            running = true;
            rgActive = false;
            presentationConfirmed = false;
            hasRouteUpdate = false;
            routeWantsActive = false;
            closedByFarGate = false;
            state.reset();
        }
        /* stop() clears static listeners so a restarted module never retains a
         * stale RouteGuidance instance. Re-register both session inputs here. */
        com.luka.carplay.core.AltScreenModule.setViewAreaModeListener(viewAreaModeListener);
        com.luka.carplay.core.AltScreenModule.setInfoModeListener(infoModeListener);
        com.luka.carplay.cluster.ClusterLayerController.setViewportListener(viewportListener);
        if (bap != null) bap.setPresentationListener(bapPresentationListener);
        final int generation;
        synchronized (presentationLock) {
            generation = ++presentationGeneration;
            presentationWake = false;
            presentationDrivePending = false;
            infoPresentationRefreshPending = false;
            rendererViewportRefreshPending = false;
            desiredInfoPhase = defaultInfoPhase();
            infoReturnDeadline = 0L;
            presentationThread = new Thread(new Runnable() {
                public void run() { presentationLoop(generation); }
            }, "carplay-rgi-presentation");
            presentationThread.setDaemon(true);
            presentationThread.start();
        }
        com.luka.carplay.core.AltScreenModule.setNavActive(false);

        CarplayBus bus = CarplayBus.getInstance();
        bus.on(CarplayBus.EVT_RGD_UPDATE, this);
        bus.start();   /* idempotent */

        /* Cold-boot catch-up: when the phone is already connected, the hook
         * may have sent its automatic sticky snapshot before this listener
         * existed and CarplayBus correctly dropped it.  Request the same
         * snapshot again now that EVT_RGD_UPDATE has a consumer.  If the hook
         * is not connected yet this send simply fails; its normal connect-time
         * replay will arrive later, after the listener is already installed. */
        boolean syncRequested = bus.send(CarplayBus.CMD_SYNC_REQ, 0, null, 0);

        Log.i(TAG, "Started (subscribed to EVT_RGD_UPDATE, sync=" + syncRequested + ")");
    }

    /**
     * Stop route guidance.
     */
    public void stop() {
        if (!running) return;
        if (activeInstance == this) activeInstance = null;
        CarplayBus.getInstance().off(CarplayBus.EVT_RGD_UPDATE);
        Thread worker;
        synchronized (presentationLock) {
            running = false;
            presentationGeneration++;
            presentationWake = true;
            presentationDrivePending = false;
            infoPresentationRefreshPending = false;
            rendererViewportRefreshPending = false;
            desiredInfoPhase = 0;
            infoReturnDeadline = 0L;
            presentationLock.notifyAll();
            worker = presentationThread;
            presentationThread = null;
        }
        synchronized (this) {
            rgActive = false;
            presentationConfirmed = false;
            hasRouteUpdate = false;
            routeWantsActive = false;
            closedByFarGate = false;
            com.luka.carplay.core.AltScreenModule.setNavActive(false);
            com.luka.carplay.core.AltScreenModule.setFarHold(false);
            if (bap != null) {
                bap.releaseInfoOnly();
                bap.onStop();
                bap.onShutdown();
                bap.setPresentationListener(null);
            }
        }
        com.luka.carplay.core.AltScreenModule.clearViewAreaModeListener(viewAreaModeListener);
        com.luka.carplay.core.AltScreenModule.clearInfoModeListener(infoModeListener);
        com.luka.carplay.cluster.ClusterLayerController.clearViewportListener(viewportListener);
        if (worker != null && worker != Thread.currentThread()) {
            try { worker.join(1000L); } catch (InterruptedException e) { Thread.currentThread().interrupt(); }
        }

        Log.i(TAG, "Stopped");
    }

    public boolean isRunning() {
        return running;
    }

    /** REPLACE mode: cancel stock nav + shut RG gate for the whole CarPlay session
     *  (called on connect, not on CarPlay-nav start).  No-op if not initialized. */
    /** @return true once the RG gate is actually shut (else caller retries). */
    public boolean engageTakeover()    { return bap != null && bap.engageTakeover(); }
    public void    disengageTakeover() { if (bap != null) bap.disengageTakeover(); }

    /* ============================================================
     * CarplayBus Listener
     * ============================================================ */

    public synchronized void onFrame(int type, int flags, byte[] payload, int len) {
        if (!running) return;
        if (type != CarplayBus.EVT_RGD_UPDATE) return;
        CarplayBus.Data d = CarplayBus.parseText(payload, len);
        if (d == null) return;

        /* Parse into state (delta) */
        parse(d);
        if (state.dirtyMask == 0) {
            if (rgActive && !presentationConfirmed) requestPresentationCheck("empty-rgi-delta");
            return;
        }

        /* Check for disconnect */
        if (state.disconnectReason != null) {
            boolean sessionStart = "new_identify".equals(state.disconnectReason)
                || "init".equals(state.disconnectReason);
            resetInfoPresentation();
            // Identify and hook init both send a reset. An idle bridge can
            // keep its hidden renderer and has no route to withdraw from BAP.
            closedByFarGate = false;
            if (bap != null) bap.releaseInfoOnly();
            if (bap != null && (!sessionStart || rgActive)) { bap.onStop(); bap.onShutdown(); }
            rgActive = false;
            presentationConfirmed = false;
            routeWantsActive = false;
            com.luka.carplay.core.AltScreenModule.setNavActive(false);  /* hide layers (ctx 81) */
            com.luka.carplay.core.AltScreenModule.setFarHold(false);
            hasRouteUpdate = false;
            state.reset();
            if (bap != null && sessionStart && com.luka.carplay.connectivity.CarPlaySettingsUi.isRgiEnabled()) {
                bap.prewarmRenderer();
            }
            return;
        }

        /*
         * Start/stop gating:
         * - Prefer explicit active authority from visible_in_app (native-like TBT_Active semantics).
         * - Fall back to route/maneuver heuristics only when visible_in_app is unknown.
         * - iOS can emit metadata-only bus updates (component_ids/current_road/etc) even when not navigating.
         *
         * Only change RG active state when we received an activation-relevant delta.
         */
        int actMask = State.DIRTY_ROUTE_STATE
            | State.DIRTY_MANEUVER_STATE
            | State.DIRTY_MANEUVER_COUNT
            | State.DIRTY_MANEUVER_LIST
            | State.DIRTY_MANEUVER_ICON
            | State.DIRTY_VISIBLE_IN_APP
            | State.DIRTY_SOURCE_SUPPORTS_RG
            | ((com.luka.carplay.connectivity.CarPlaySettingsUi.isRgiFarHidden() || closedByFarGate)
                ? State.DIRTY_DIST_MAN : 0);
        boolean hasActivationDelta = (state.dirtyMask & actMask) != 0;

        if (hasActivationDelta) {
            boolean explicitClear = ((state.dirtyMask & State.DIRTY_MANEUVER_COUNT) != 0)
                && (state.maneuverCount == 0);

            /*
             * visible_in_app is iAP2 RouteGuidanceUpdate TLV 0x0F.  Verified against Apple's own
             * source (accessoryd 23G71, +[ACCNavigationRouteGuidanceUpdateInfo keyForType:] case 0xF):
             * it is ACCNav_RGUpdate_RouteGuidanceBeingShownInApp -- whether the nav app's guidance UI
             * is currently ON SCREEN, NOT whether a route is active.  iOS sends it 0 for third-party
             * maps and whenever the nav app isn't the foreground CarPlay app, even mid-route, so it
             * must NOT override an otherwise-active route (issue #8: 3rd-party nav on iOS 26+ showed
             * cached info then vanished within a second).  Route activity comes from the separate
             * fields RouteGuidanceState / ManeuverCount / maneuver list.
             */
            boolean routeLooksActive = (state.routeState >= ROUTE_STATE_ROUTE_SET)
                || (state.maneuverCount > 0)
                || (state.maneuverOrder != null && state.maneuverOrder.length > 0);
            boolean hasActiveAuthority = (state.visibleInApp >= 0);
            boolean wantActive;
            if (hasActiveAuthority) {
                /* being-shown-in-app=1 activates; being-shown-in-app=0 only deactivates when the
                 * route itself no longer looks active (real end-of-route is still caught by the
                 * routeState==NO_ROUTE_SET hard override below). */
                wantActive = (state.visibleInApp != 0) || routeLooksActive;
            } else {
                wantActive = routeLooksActive;
                if (explicitClear && state.routeState < ROUTE_STATE_ROUTE_SET) {
                    wantActive = false;
                }
            }
            if (state.sourceSupportsRg == 0) wantActive = false;

            /* route_state=0 (NO_ROUTE_SET) is authoritative -- no route means
             * nothing to show, regardless of stale visible_in_app from C hook. */
            if (state.routeState == ROUTE_STATE_NO_ROUTE_SET) wantActive = false;
            /* "Hidden" option: a far-away next maneuver counts as no route, so the stock stop
             * path closes the overlay and the stock start path reopens it. */
            boolean wasFarClosed = closedByFarGate;
            boolean farClosed = wantActive
                && com.luka.carplay.connectivity.CarPlaySettingsUi.isRgiEnabled()
                && com.luka.carplay.connectivity.CarPlaySettingsUi.isRgiFarHidden()
                && BAPBridge.isBeyondRevealDistance(state, rgActive);
            closedByFarGate = farClosed;
            if (farClosed) wantActive = false;
            if (!wantActive && routeWantsActive) resetInfoPresentation();
            if (!wantActive) bapStartPendingLogged = false;
            routeWantsActive = wantActive;

            /* Re-check running: a frame captured by the bus dispatcher just before stop()
             * must not resurrect the bridge (bap.onStart re-shuts the gate + relaunches the
             * renderer) after disconnect already tore it down.  running is volatile and stop()
             * clears it before bap teardown. */
            if (!running) { state.clearDirty(); return; }

            boolean effectiveWant = wantActive
                && com.luka.carplay.connectivity.CarPlaySettingsUi.isRgiEnabled();

            /* Hidden option: keep the hook's RGI state on across the closed gap, set before the
             * close below so the Maps cluster URL never flips to the cards-visible one. */
            if (farClosed) {
                com.luka.carplay.core.AltScreenModule.setFarHold(true);
                if (bap != null) bap.setInfoOnly(true);   /* the route-end shutdown below keeps the status text */
            }

            if (effectiveWant && !rgActive) {
                Log.i(TAG, "RG activate: route_state=" + state.routeState
                    + " maneuver_count=" + state.maneuverCount
                    + " visible_in_app=" + state.visibleInApp
                    + " source_supports_rg=" + state.sourceSupportsRg);
                /* ctx 80 (black backing + maneuver plane) and the Maps /map URL follow the BAP
                 * start itself: that is the edge on which the Kombi animates its KDK slot in, so
                 * waiting for FRAME_READY only left the slot empty next to Maps' own turn card
                 * (seen 2026-09-21).  presentationConfirmed still tracks renderer/BAP readiness
                 * for the text hold and position scroll, but no longer gates the context. */
                presentationConfirmed = false;
                rgActive = startBap();
                com.luka.carplay.core.AltScreenModule.setNavActive(rgActive);
                if (!rgActive) {
                    if (!bapStartPendingLogged) {
                        Log.w(TAG, "RG activation pending: BAP start did not complete; keeping ctx 81");
                        bapStartPendingLogged = true;
                    }
                    requestPresentationCheck("bap-start-pending");
                } else {
                    bapStartPendingLogged = false;
                }
            } else if (!effectiveWant && rgActive) {
                Log.i(TAG, "RG deactivate: route_state=" + state.routeState
                    + " maneuver_count=" + state.maneuverCount
                    + " visible_in_app=" + state.visibleInApp
                    + " source_supports_rg=" + state.sourceSupportsRg);
                /* With C hook debounce, transient route_state=0 never reaches
                 * Java — any deactivation here is genuine (source_supports_rg=0,
                 * visibleInApp=0, or real route end).  End route; preserve pixels until VC withdraws KDK visibility. */
                if (bap != null) { bap.onStop(); bap.onRouteEnd(); }
                rgActive = false;
                presentationConfirmed = false;
                /* RGI off -> hide the CarPlay cluster layers (ctx 81 = map only). */
                com.luka.carplay.core.AltScreenModule.setNavActive(false);
            }

            /* Release the hold only after the overlay reopened (or the route ended, not while
             * bap-start-pending is waiting to retry onStart()). */
            if (wasFarClosed && !farClosed && (!effectiveWant || rgActive)) {
                com.luka.carplay.core.AltScreenModule.setFarHold(false);
                if (!rgActive && bap != null) bap.releaseInfoOnly();   /* no reopen: hand the text back */
            }
        }

        if (!rgActive) {
            /* Hidden option: the overlay is closed, the status bar keeps the CarPlay route text. */
            if (closedByFarGate && bap != null) {
                bap.publishInfoOnly(state, desiredInfoPhase);
                if (bap.takePositionScrollChange()) wakePositionScroll();
            }
            state.clearDirty();
            return;
        }

        /* Send only while RG is active to avoid fighting native BAP when inactive */
        if (bap != null) {
            // Text sent before context 80 was visible must still receive its
            // complete first hold when a live delta confirms the presentation.
            if (!presentationConfirmed || !bap.isPresentationReady()) bap.suspendPositionScroll();
            boolean updatePublished = bap.update(state);
            boolean rendererAndBapReady = bap.isPresentationReady();
            /* First entry to ctx 80 requires THIS cached/current RGI update to have completed.
             * After that, an unrelated recoverable BAP delta error must not flicker the context;
             * renderer link loss still drops readiness immediately on the next update. */
            boolean confirmed = rendererAndBapReady && (presentationConfirmed || updatePublished);
            if (confirmed != presentationConfirmed) {
                presentationConfirmed = confirmed;
                if (confirmed) {
                    Log.i(TAG, "RG presentation CONFIRMED: BAP snapshot published + popup frame ready");
                } else {
                    Log.w(TAG, "RG presentation lost: keeping route state and ctx 80");
                }
            }
            if (updatePublished) state.clearDirty();
            if (bap.takePositionScrollChange() || !confirmed) wakePositionScroll();
            if (!confirmed || !updatePublished) requestPresentationCheck("presentation-update-pending");
        }
    }

    public static void onRgiSettingsChanged() {
        RouteGuidance rg = activeInstance;
        if (rg != null) {
            /* Always hand off takeover/teardown to the serialized presentation worker
             * (never mutate BAPBridge or run RouteManager on the HMI thread). */
            rg.requestPresentationCheck("rgi-settings-change");
        }
    }

    /**
     * CarPlay settings "Default Route Info" or "Route Info Auto-Return" changed.
     * A new default view shows at once; a new hold applies to the view already picked
     * with OK (Until OK keeps it, 20 s / 60 s count from now).
     */
    public static void onRgiInfoSettingsChanged(boolean defaultViewChanged) {
        RouteGuidance rg = activeInstance;
        if (rg != null) rg.applyInfoSettings(defaultViewChanged);
    }

    private void applyInfoSettings(boolean defaultViewChanged) {
        int phase;
        synchronized (presentationLock) {
            if (!running) return;
            int defaultPhase = defaultInfoPhase();
            if (defaultViewChanged) {
                desiredInfoPhase = defaultPhase;
                infoPresentationRefreshPending = true;
            }
            infoReturnDeadline = 0L;
            // A pending publication arms its own hold in driveInfoPresentation.
            long hold = infoHoldMs();
            if (desiredInfoPhase != defaultPhase && !infoPresentationRefreshPending && hold > 0L)
                infoReturnDeadline = System.currentTimeMillis() + hold;
            phase = desiredInfoPhase;
            presentationWake = true;
            presentationLock.notifyAll();
        }
        Log.i(TAG, "route-info settings: default=" + defaultInfoPhase() + " hold=" + infoHoldMs()
            + "ms phase=" + phase);
    }

    /** Phase the route info starts in and returns to: 0 road info, 1 arrival time / time remaining. */
    static int defaultInfoPhase() {
        return com.luka.carplay.connectivity.CarPlaySettingsUi.getRgiInfoView()
            == com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_INFO_VIEW_ARRIVAL ? 1 : 0;
    }

    /** How long the phase picked with OK stays before the default returns; 0 = until OK is pressed again. */
    static long infoHoldMs() {
        switch (com.luka.carplay.connectivity.CarPlaySettingsUi.getRgiInfoHold()) {
            case com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_INFO_HOLD_LONG: return INFO_HOLD_LONG_MS;
            case com.luka.carplay.connectivity.CarPlaySettingsUi.RGI_INFO_HOLD_UNTIL_OK: return 0L;
            default: return INFO_HOLD_SHORT_MS;
        }
    }

    /**
     * Called with the route monitor held. BAP start opens the session in the phase the
     * worker would publish (the settings default, or an OK pick made while Hidden), before
     * the first route text, so the other view never flashes and one OK press always switches.
     */
    private boolean startBap() {
        if (bap == null || !bap.onStart()) return false;
        int phase;
        synchronized (presentationLock) { phase = desiredInfoPhase; }
        bap.presetInfoPhase(state, phase);
        return true;
    }

    private void requestPresentationCheck(String reason) {
        synchronized (presentationLock) {
            if (!running) return;
            presentationDrivePending = true;
            presentationWake = true;
            presentationLock.notifyAll();
        }
    }

    /**
     * View is a hard presentation boundary: reset to the default phase and immediately
     * replay the cached real position/ETA on the serialized worker.
     */
    private void requestViewAreaRefresh(int mode) {
        synchronized (presentationLock) {
            if (!running) return;
            desiredInfoPhase = defaultInfoPhase();
            infoReturnDeadline = 0L;
            infoPresentationRefreshPending = true;
            rendererViewportRefreshPending = true;
            presentationWake = true;
            presentationLock.notifyAll();
        }
        Log.i(TAG, "viewArea info phase reset=0 queued: "
            + (mode == com.luka.carplay.core.AltScreenModule.VIEWAREA_SMALLSCREEN ? "smallscreen" : "fullscreen"));
    }

    /** Steering-wheel encoder press: toggle phase without touching the HMI/BAP caller thread. */
    private synchronized void requestInfoModeToggle() {
        /* Same phase toggle in both views: phase 0 shows TurnTo/SignPost in FctID 20
         * (or current road in FctID 19); phase 1 puts U+25CC + duration (smallscreen)
         * or arrival + duration (fullscreen) in FctID 19 and stages clearing FctID 20
         * once FctID 19 settles.  The old smallscreen branch flipped FctID 22's
         * timeInfoType instead, which the cluster cannot render - it has no
         * remaining-duration widget - so it only blanked the clock. */
        if (!running || !(rgActive || closedByFarGate)) {
            Log.i(TAG, "route-info toggle ignored without active RGI");
            return;
        }
        int phase;
        synchronized (presentationLock) {
            if (!running) return;
            desiredInfoPhase ^= 1;
            infoReturnDeadline = 0L;
            phase = desiredInfoPhase;
            infoPresentationRefreshPending = true;
            presentationWake = true;
            presentationLock.notifyAll();
        }
        Log.i(TAG, "route-info phase=" + phase + " queued");
    }

    /** Called with the route monitor held, before ending its BAP session. */
    private void resetInfoPresentation() {
        synchronized (presentationLock) {
            desiredInfoPhase = defaultInfoPhase();
            infoReturnDeadline = 0L;
            infoPresentationRefreshPending = false;
        }
    }

    /** Called with presentationLock held. No polling while the default view is selected
     *  or the OK pick is held until the next OK. */
    private long infoReturnWait(long now) {
        if (desiredInfoPhase == defaultInfoPhase() || infoReturnDeadline == 0L) return -1L;
        long hold = infoHoldMs();
        if (hold <= 0L) {
            infoReturnDeadline = 0L;
            return -1L;
        }
        long wait = infoReturnDeadline - now;
        // HU wall-clock correction must not leave the OK pick selected for hours.
        if (wait > hold) {
            infoReturnDeadline = now + hold;
            wait = hold;
        }
        return wait > 0L ? wait : 0L;
    }

    private void wakePositionScroll() {
        synchronized (presentationLock) {
            presentationWake = true;
            presentationLock.notifyAll();
        }
    }

    /** No lock inversion: never take RouteGuidance.this inside presentationLock. */
    private synchronized long drivePositionScroll() {
        if (!running || bap == null) return -1L;
        long now = System.currentTimeMillis();
        /* Hidden option: while the overlay is closed the status text still scrolls; it needs no renderer. */
        if (!(rgActive || closedByFarGate)) {
            bap.suspendPositionScroll();
            return -1L;
        }
        if (rgActive && (!presentationConfirmed || !bap.isPresentationReady())) {
            bap.suspendPositionScroll();
            bap.tickRouteTextHandoff(now);
            return bap.routeTextHandoffWait(now);
        }
        bap.tickPositionScroll(now);
        return bap.positionScrollWait(now);
    }

    private void presentationLoop(int generation) {
        long retryAt = 0L;
        long textWait = 0L;
        boolean retryPresentation = false, retryViewport = false, retryInfo = false;
        while (true) {
            synchronized (presentationLock) {
                if (!running || generation != presentationGeneration) return;
                long now = System.currentTimeMillis();
                long retryWait = retryAt == 0L ? -1L : retryAt - now;
                // Wall-clock changes must not strand recovery for hours.
                if (retryWait > PRESENTATION_RETRY_MS) retryWait = PRESENTATION_RETRY_MS;
                long wait = textWait;
                long infoWait = infoReturnWait(now);
                if (infoWait >= 0L && (wait < 0L || infoWait < wait)) wait = infoWait;
                if (retryWait >= 0L && (wait < 0L || retryWait < wait)) wait = retryWait;
                if (retryAt != 0L && retryWait <= 0L) wait = 0L;
                if (running && generation == presentationGeneration && !presentationWake && wait != 0L) {
                    try {
                        if (wait < 0L) presentationLock.wait();
                        else presentationLock.wait(wait);
                    } catch (InterruptedException e) { Thread.currentThread().interrupt(); return; }
                }
                if (!running || generation != presentationGeneration) return;
            }

            // Never acquire the route monitor while holding presentationLock.
            // Recheck generation AFTER acquiring it: stop/start may have retired
            // this worker while it waited for an onFrame publication to finish.
            synchronized (this) {
                boolean drivePresentation, refreshViewport;
                int infoPhase = -1;
                synchronized (presentationLock) {
                    if (!running || generation != presentationGeneration) return;
                    presentationWake = false;
                    long now = System.currentTimeMillis();
                    if (infoReturnWait(now) == 0L) {
                        desiredInfoPhase = defaultInfoPhase();
                        infoReturnDeadline = 0L;
                        infoPresentationRefreshPending = true;
                    }
                    boolean retryDue = retryAt != 0L && (now >= retryAt || retryAt - now > PRESENTATION_RETRY_MS);
                    drivePresentation = presentationDrivePending || (retryDue && retryPresentation);
                    presentationDrivePending = false;
                    refreshViewport = rendererViewportRefreshPending || (retryDue && retryViewport);
                    rendererViewportRefreshPending = false;
                    if (infoPresentationRefreshPending || (retryDue && retryInfo)) {
                        // Read the latest requested mode, including route-end/View
                        // resets. Never retain a failed old mode in the retry timer.
                        infoPhase = desiredInfoPhase;
                        infoPresentationRefreshPending = false;
                    }
                    if (retryDue) retryAt = 0L;
                }

                if (infoPhase >= 0) retryInfo = !driveInfoPresentation(infoPhase);
                if (refreshViewport) retryViewport = !driveRendererViewport();
                if (drivePresentation) retryPresentation = driveCachedPresentation();
                // Apply View/OK/readiness changes before an already-due text step.
                textWait = drivePositionScroll();
                if (retryPresentation || retryViewport || retryInfo) {
                    if (retryAt == 0L) retryAt = System.currentTimeMillis() + PRESENTATION_RETRY_MS;
                    // A failed replay can notify its own readiness callback. Coalesce
                    // only that replay request; preserve View/OK and viewport events.
                    synchronized (presentationLock) {
                        if (retryPresentation) presentationDrivePending = false;
                        presentationWake = presentationDrivePending || infoPresentationRefreshPending
                            || rendererViewportRefreshPending;
                    }
                } else retryAt = 0L;
            }
        }
    }

    /** Serialized with maneuver updates; retries backpressure without replaying BAP. */
    private synchronized boolean driveRendererViewport() {
        if (!running || bap == null || !rgActive) return true;
        return bap.refreshRendererViewport();
    }

    /** Serialized with onFrame/stop; publishes cached FctID 19/20/22 immediately. */
    private synchronized boolean driveInfoPresentation(int phase) {
        if (!running || bap == null || !(rgActive || closedByFarGate)) return true;
        boolean applied = rgActive ? bap.refreshInfoPresentation(state, phase)
                                   : bap.publishInfoOnly(state, phase);
        if (applied && phase != defaultInfoPhase()) {
            synchronized (presentationLock) {
                // Arm once after publication. Deltas/recovery retries do not
                // extend the OK pick; View or a newer OK request supersedes this one.
                long hold = infoHoldMs();
                if (hold > 0L && desiredInfoPhase == phase && !infoPresentationRefreshPending
                        && infoReturnDeadline == 0L)
                    infoReturnDeadline = System.currentTimeMillis() + hold;
            }
        }
        return applied;
    }

    /** Serialized with onFrame/stop so cached State and BAP are never mutated concurrently. */
    private synchronized boolean driveCachedPresentation() {
        if (!running || bap == null) return false;
        boolean rgiEnabled = com.luka.carplay.connectivity.CarPlaySettingsUi.isRgiEnabled();
        if (!rgiEnabled) {
            if (rgActive) {
                bap.onStop();
                bap.onRouteEnd();
                rgActive = false;
                presentationConfirmed = false;
                com.luka.carplay.core.AltScreenModule.setNavActive(false);
            }
            /* Route Guidance switched off while the Hidden gate holds the overlay closed. */
            if (closedByFarGate) {
                closedByFarGate = false;
                com.luka.carplay.core.AltScreenModule.setFarHold(false);
                bap.releaseInfoOnly();
            }
            /* Reopen native RG gate strictly AFTER CarPlay BAP teardown (onRouteEnd)
             * so stock native BAP replay is never clobbered by a late RGStatus(0). */
            if (bap.isTakeoverEngaged() || bap.isBapGuidanceOwned()) {
                bap.disengageTakeover();
            }
            return false;
        }

        /* When RGI is enabled (including live OFF -> ON toggle mid-session), ensure the
         * native RG gate is shut and retry on the 500ms worker cadence if Navigation
         * wasn't ready yet, even before a CarPlay route starts.  Skip once takeoverComplete
         * so a concurrent POSITION/MAP_OVERLAY installScheduled never stalls presentation.
         * Never block renderer prewarm while waiting for Navigation takeover. */
        boolean takeoverPending = !rgActive && !bap.isTakeoverComplete() && !bap.engageTakeover();

        /* Re-evaluate the Hidden gate on settings changes (e.g. leaving Hidden or changing
         * Preview Timing while stationary) without waiting for the next distance delta. */
        boolean wasFarClosed = closedByFarGate;
        if (routeWantsActive || wasFarClosed) {
            boolean farClosed = com.luka.carplay.connectivity.CarPlaySettingsUi.isRgiFarHidden()
                && BAPBridge.isBeyondRevealDistance(state, rgActive);
            closedByFarGate = farClosed;
            routeWantsActive = !farClosed;
            if (farClosed) {
                com.luka.carplay.core.AltScreenModule.setFarHold(true);
                bap.setInfoOnly(true);
            }
        }

        if (!routeWantsActive) {
            if (rgActive) {
                bap.onStop();
                bap.onRouteEnd();
                rgActive = false;
                presentationConfirmed = false;
                com.luka.carplay.core.AltScreenModule.setNavActive(false);
            }
            if (closedByFarGate) {
                bap.publishInfoOnly(state, desiredInfoPhase);
                if (bap.takePositionScrollChange()) wakePositionScroll();
            } else if (wasFarClosed) {
                com.luka.carplay.core.AltScreenModule.setFarHold(false);
                bap.releaseInfoOnly();
            }
            bap.continueRendererPrewarm();
            return takeoverPending;
        }
        if (takeoverPending) {
            return true;
        }

        if (!rgActive) {
            rgActive = startBap();
            if (!rgActive) return true;
            com.luka.carplay.core.AltScreenModule.setNavActive(true);
            com.luka.carplay.core.AltScreenModule.setFarHold(false);
        }
        if (wasFarClosed && !closedByFarGate) {
            com.luka.carplay.core.AltScreenModule.setFarHold(false);
        }

        // FRAME_READY can win the race with the worker's first wake. Rebase
        // hidden text even if the worker never observed an unready renderer.
        if (!presentationConfirmed || !bap.isPresentationReady()) bap.suspendPositionScroll();

        if (!bap.preparePresentation()) {
            if (presentationConfirmed) {
                presentationConfirmed = false;
                Log.w(TAG, "RG presentation lost: renderer not ready; keeping ctx 80");
            }
            return true;
        }

        /* The primer proved the current renderer can swap. Now replay the cached RGI snapshot so
         * displayable 98 contains the real current maneuver before context 80 is exposed. */
        state.markAllDirtyForReplay();
        boolean published = bap.update(state);
        if (published) state.clearDirty();
        boolean confirmed = bap.isPresentationReady() && (presentationConfirmed || published);
        if (confirmed != presentationConfirmed) {
            presentationConfirmed = confirmed;
            if (confirmed) Log.i(TAG, "RG presentation CONFIRMED from cached snapshot");
        }
        return !confirmed || !published;
    }

    /* ============================================================
     * Parsing
     * ============================================================ */

    private void parse(CarplayBus.Data d) {
        // Dirty means pending publication, not just changed in this frame.
        // Keep failed HUD/renderer updates across subsequent distance-only deltas.
        if (d.has("route_generation")) {
            long generation = d.num64("route_generation", -1L);
            if (generation >= 0L && state.routeGeneration >= 0L && generation < state.routeGeneration) {
                // Native generations use a monotonic clock, including hook respawns. Drop the
                // entire old frame before it can clear route authority, slots or pending dirty bits.
                // A real disconnect resets state, allowing the next session's first generation.
                return;
            }
            if (generation >= 0L && generation != state.routeGeneration) {
                // Native resets can be hidden by debounce and reuse every slot
                // version. Reset content before applying this generation's fields,
                // retaining route authority until the source updates it below.
                state.routeGeneration = generation;
                state.clearRouteContent();
                state.sourceName = null;
                state.appleLocalizedKey = null;
                state.loadingSourceExplicit = false;
            }
        }
        boolean isRouteUpdateDelta =
            d.has("route_state") ||
            d.has("maneuver_state") ||
            d.has("maneuver_count") ||
            d.has("maneuver_list") ||
            d.has("dist_dest_m") ||
            d.has("dist_maneuver_m") ||
            d.has("eta_seconds") ||
            d.has("time_remaining_seconds") ||
            d.has("current_road") ||
            d.has("destination") ||
            d.has("visible_in_app") ||
            d.has("component_ids") ||
            d.has("component_count") ||
            d.has("source_supports_rg") || d.has("source_name");
        if (isRouteUpdateDelta) {
            hasRouteUpdate = true;
        }

        int prevRouteStateForSource = state.routeState;
        int nextRouteStateForSource = d.has("route_state")
            ? d.num("route_state", prevRouteStateForSource) : prevRouteStateForSource;
        String prevSourceNameForLoading = state.sourceName;
        if (d.has("source_name")) {
            String name = d.has("source_supports_rg") && d.num("source_supports_rg", -1) == 0
                ? null : d.str("source_name", "");
            if (!strEq(state.sourceName, name)) {
                boolean boundary = NavigationStack.isSourceBoundary(
                    state.sourceName, name, prevRouteStateForSource, nextRouteStateForSource,
                    state.loadingSourceExplicit, state.appleLocalizedKey);
                boolean stackChanged = NavigationStack.forSource(state.sourceName) != NavigationStack.forSource(name);
                if (boundary) {
                    state.clearRouteContent();
                    state.appleLocalizedKey = null;
                    state.loadingSourceExplicit = false;
                } else {
                    String alias = NavigationStack.confirmedAppleAlias(
                        state.sourceName, name, prevRouteStateForSource, nextRouteStateForSource,
                        state.loadingSourceExplicit);
                    if (alias != null) state.appleLocalizedKey = alias;
                }
                state.sourceName = name;
                if (boundary || stackChanged) {
                    state.sourceRevision++;
                    state.markDirty(State.DIRTY_MANEUVER_ICON);
                }
                Log.i(TAG, "Navigation source=\"" + name + "\" stack="
                    + NavigationStack.forSource(name).name + " (display-name match)");
            }
        }
        if (nextRouteStateForSource == ROUTE_STATE_NO_ROUTE_SET) {
            state.appleLocalizedKey = null;
            state.loadingSourceExplicit = false;
        } else if (d.has("source_loading_explicit")) {
            state.loadingSourceExplicit = d.num("source_loading_explicit", 0) != 0;
        } else if (nextRouteStateForSource == 3) {
            if (d.has("source_name")
                    && (!strEq(prevSourceNameForLoading, state.sourceName)
                        || prevRouteStateForSource == 3)) {
                state.loadingSourceExplicit = NavigationStack.sourceKey(state.sourceName).length() > 0;
            }
        } else {
            state.loadingSourceExplicit = false;
        }

        if (d.has("disconnect_reason")) {
            String v = d.str("disconnect_reason");
            if (!strEq(state.disconnectReason, v)) {
                state.disconnectReason = v;
                state.markDirty(State.DIRTY_DISCONNECT);
            }
        } else if (state.disconnectReason != null && d.size() > 0) {
            /* One-shot field: clear on any subsequent non-empty update */
            state.disconnectReason = null;
            state.markDirty(State.DIRTY_DISCONNECT);
        }
        if (d.has("source_supports_rg")) {
            int v = d.num("source_supports_rg", -1);
            if (v == 0) {
                state.appleLocalizedKey = null;
                state.loadingSourceExplicit = false;
            }
            if (v == 0 && state.sourceName != null) {
                state.sourceName = null;
                state.sourceRevision++;
                state.markDirty(State.DIRTY_MANEUVER_ICON);
            }
            if (v != state.sourceSupportsRg) {
                state.sourceSupportsRg = v;
                state.markDirty(State.DIRTY_SOURCE_SUPPORTS_RG);
                /*
                 * MHI3 (dio_manager) uses the "source supports route guidance" signal to suppress
                 * route guidance updates. For our VC/HUD bridge, treat support==0 as a hard clear
                 * to prevent stale icons/distances from lingering.
                 */
                if (v == 0) {
                    /* support=0 is the authoritative hard-clear edge even if an earlier transient
                     * route_state=0 already changed routeState.  Never let that transient suppress
                     * clearing cached slots/lane data. */
                    if (state.routeState != ROUTE_STATE_NO_ROUTE_SET) {
                        state.routeState = ROUTE_STATE_NO_ROUTE_SET;
                        state.markDirty(State.DIRTY_ROUTE_STATE);
                    }
                    if (state.maneuverCount != 0) {
                        state.maneuverCount = 0;
                        state.markDirty(State.DIRTY_MANEUVER_COUNT);
                    }
                    state.maneuverOrder = null;
                    state.markDirty(State.DIRTY_MANEUVER_LIST);
                    state.clearAllManeuverSlots();
                    state.laneGuidanceShowing = -1;
                    state.laneGuidanceIndex = -1;
                    state.markDirty(State.DIRTY_MANEUVER_ICON | State.DIRTY_MANEUVER_TEXT | State.DIRTY_LANE_GUIDANCE);
                }
            }
        }
        if (d.has("route_state")) {
            int v = d.num("route_state", -1);
            /*
             * route_state=0 handling.
             *
             * iOS sends transient route_state=0 during route setup and periodically
             * during active navigation (~every 30s).  A full per-slot clear here
             * causes permanent data loss because iOS doesn't resend 0x5202 for
             * already-sent maneuver indices, and it causes visible flicker on the
             * cluster (NO_SYMBOL + distance=-1 for ~1s each cycle).
             *
             * Only do a full per-slot clear when we have positive evidence of a
             * genuine route end: sourceSupportsRg=0 or disconnect_reason set.
             * Transient route_state=0 only resets count and order so BAPBridge
             * can suppress maneuver output without losing cached data.
             */
            if (v == 0) {
                if (state.routeState != 0) {
                    state.routeState = 0;
                    state.markDirty(State.DIRTY_ROUTE_STATE);
                }
                if (state.maneuverCount != 0) {
                    state.maneuverCount = 0;
                    state.markDirty(State.DIRTY_MANEUVER_COUNT);
                }
                state.maneuverOrder = null;
                state.markDirty(State.DIRTY_MANEUVER_LIST);
                state.laneGuidanceShowing = -1;
                state.laneGuidanceIndex = -1;
                state.markDirty(State.DIRTY_MANEUVER_ICON | State.DIRTY_MANEUVER_TEXT | State.DIRTY_LANE_GUIDANCE);
                /* Per-slot data (mType, mTurnAngle, etc.) is NOT cleared here.
                 * It is preserved so that when count>0 returns, BAPBridge can
                 * immediately display the correct maneuver icons.
                 * Full per-slot clear only happens on sourceSupportsRg=0 or
                 * disconnect_reason (handled elsewhere). */
            } else if (v > 0) {
                if (v != state.routeState) {
                    state.routeState = v;
                    state.markDirty(State.DIRTY_ROUTE_STATE);
                }
            }
        }
        if (d.has("maneuver_state")) {
            int v = d.num("maneuver_state", -1);
            /* MHI3 EManeuverState: 0..3 are valid (CONTINUE/INITIAL/PREPARE/EXECUTE). */
            if (v >= 0 && v <= 3 && v != state.maneuverState) {
                state.maneuverState = v;
                state.markDirty(State.DIRTY_MANEUVER_STATE);
            }
        }
        if (d.has("maneuver_count")) {
            int v = d.num("maneuver_count", 0);
            if (v != state.maneuverCount) {
                state.maneuverCount = v;
                state.markDirty(State.DIRTY_MANEUVER_COUNT);
                /*
                 * Explicit clear: iOS (and injected test frames) can send maneuver_count=0 without
                 * sending maneuver_list. Treat that as a real clear and drop cached order,
                 * otherwise BAPBridge may keep re-sending stale maneuver icons.
                 */
                if (v == 0) {
                    state.maneuverOrder = null;
                    state.markDirty(State.DIRTY_MANEUVER_LIST);
                    /*
                     * Don't clear per-slot data (mType, mTurnAngle, etc.) here.
                     *
                     * The slot data was written by the C hook from real 0x5202 ManeuverUpdate
                     * messages and corresponds to valid maneuver info.  Bus deltas only report
                     * changes, so if we clear Java state, the bus won't re-send unchanged values,
                     * and we lose the data permanently until a new 0x5202 arrives.
                     *
                     * maneuver_count=0 can be transient - iOS briefly clears the count before
                     * re-populating (observed at route start).  By preserving slot data we avoid
                     * the race where maneuver_list advances to slots whose data was cleared.
                     *
                     * Full per-slot clear happens only on:
                     *   - source_supports_rg=0  (hard reset)
                     *   - a new route_generation  (clearAllManeuverSlots)
                     *   - a disconnect reason
                     * route_state=0 only resets count and order (see its handler).
                     */
                }
            }
        }
        if (d.has("maneuver_list")) {
            /*
             * MHI3 behaviour:
             * - maneuver_list missing -> keep previous (null or last value)
             * - maneuver_list present but empty -> treat as an explicit empty list
             */
            String raw = d.str("maneuver_list", null);
            int[] v;
            if (raw == null) {
                v = null;
            } else if (raw.length() == 0) {
                v = new int[0];
            } else {
                v = d.intList("maneuver_list");
            }
            if (!intArrayEq(state.maneuverOrder, v)) {
                state.maneuverOrder = v;
                state.markDirty(State.DIRTY_MANEUVER_LIST);
            }
        }
        if (d.has("visible_in_app")) {
            int raw = d.num("visible_in_app", -1);
            int v = (raw == 0 || raw == 1) ? raw : -1;
            if (v != state.visibleInApp) {
                state.visibleInApp = v;
                state.markDirty(State.DIRTY_VISIBLE_IN_APP);
            }
        }
        if (d.has("lane_guidance_showing")) {
            int v = d.num("lane_guidance_showing", -1);
            if (v != state.laneGuidanceShowing) {
                state.laneGuidanceShowing = v;
                state.markDirty(State.DIRTY_LANE_GUIDANCE);
            }
        }
        if (d.has("lane_guidance_index")) {
            int v = d.num("lane_guidance_index", -1);
            if (v != state.laneGuidanceIndex) {
                state.laneGuidanceIndex = v;
                state.markDirty(State.DIRTY_LANE_GUIDANCE);
            }
        }

        if (d.has("dist_dest_m")) {
            int v = d.num("dist_dest_m", -1);
            if (v != state.distDestM) {
                state.distDestM = v;
                state.markDirty(State.DIRTY_DIST_DEST);
            }
        }
        if (d.has("dist_maneuver_m")) {
            int v = d.num("dist_maneuver_m", -1);
            if (v != state.distManeuverM) {
                state.distManeuverM = v;
                state.markDirty(State.DIRTY_DIST_MAN);
            }
        }
        if (d.has("eta_seconds")) {
            int v = d.num("eta_seconds", -1);
            if (v != state.etaSeconds) {
                state.etaSeconds = v;
                state.markDirty(State.DIRTY_ETA);
            }
        }
        if (d.has("time_remaining_seconds")) {
            long v = d.num64("time_remaining_seconds", -1);
            if (v != state.timeRemainingSeconds) {
                state.timeRemainingSeconds = v;
                state.timeRemainingSampleSeconds = v >= 0L ? BAPBridge.getUtcMillis() / 1000L : -1L;
                state.markDirty(State.DIRTY_TIME_REMAINING);
            }
        }
        if (d.has("current_road")) {
            String v = d.str("current_road");
            if (!strEq(state.currentRoad, v)) {
                state.currentRoad = v;
                state.markDirty(State.DIRTY_CURRENT_ROAD);
            }
        }
        if (d.has("destination")) {
            String v = d.str("destination");
            if (!strEq(state.destination, v)) {
                state.destination = v;
                state.markDirty(State.DIRTY_DESTINATION);
            }
        }

        /* Parse lane-guidance cache lg0_, lg1_, ... */
        for (int i = 0; i < MAX_MANEUVERS; i++) {
            String p = "lg" + i + "_";

            if (d.has(p + "index")) {
                int v = d.num(p + "index", -1);
                if (v != state.lgIndex[i]) {
                    state.lgIndex[i] = v;
                    state.lgLaneCount[i] = -1;
                    state.lgLaneComplete[i] = -1;
                    state.lgLanePositions[i] = null;
                    state.lgLaneDirections[i] = null;
                    state.lgLaneStatus[i] = null;
                    state.lgLaneAngles[i] = null;
                    state.markDirty(State.DIRTY_LANE_GUIDANCE);
                }
            }
            if (d.has(p + "lane_count")) {
                int v = d.num(p + "lane_count", -1);
                if (v != state.lgLaneCount[i]) {
                    state.lgLaneCount[i] = v;
                    state.markDirty(State.DIRTY_LANE_GUIDANCE);
                }
            }
            if (d.has(p + "lane_complete")) {
                int v=d.num(p+"lane_complete",-1);
                if(v!=state.lgLaneComplete[i]) {
                    state.lgLaneComplete[i]=v;state.markDirty(State.DIRTY_LANE_GUIDANCE);
                }
            }
            if (d.has(p + "lane_positions")) {
                int[] v = d.intList(p + "lane_positions");
                if (!intArrayEq(state.lgLanePositions[i], v)) {
                    state.lgLanePositions[i] = v;
                    state.markDirty(State.DIRTY_LANE_GUIDANCE);
                }
            }
            if (d.has(p + "lane_directions")) {
                int[] v = d.intList(p + "lane_directions");
                if (!intArrayEq(state.lgLaneDirections[i], v)) {
                    state.lgLaneDirections[i] = v;
                    state.markDirty(State.DIRTY_LANE_GUIDANCE);
                }
            }
            if (d.has(p + "lane_status")) {
                int[] v = d.intList(p + "lane_status");
                if (!intArrayEq(state.lgLaneStatus[i], v)) {
                    state.lgLaneStatus[i] = v;
                    state.markDirty(State.DIRTY_LANE_GUIDANCE);
                }
            }
            if (d.has(p + "lane_angles")) {
                int[][] v = parseLaneAnglesMatrix(d.str(p + "lane_angles", null));
                if (!intMatrixEq(state.lgLaneAngles[i], v)) {
                    state.lgLaneAngles[i] = v;
                    state.markDirty(State.DIRTY_LANE_GUIDANCE);
                }
            }
        }

        /* Parse maneuvers m0_, m1_, ... */
        for (int i = 0; i < MAX_MANEUVERS; i++) {
            String p = "m" + i + "_";

            /* MHI3 gating: discard ALL per-index maneuver data for this slot when we have no route
             * update yet, or the maneuver list is explicitly empty (canProcessManeuverIndex is
             * index-independent — it's a global "accept maneuver data right now?" check).
             * Gate on the predicate ALONE: the old key-list form omitted z_level/exit_info/
             * exit_angle,
             * so a delta carrying only those keys bypassed the gate and polluted a rejected slot
             * (audit #7).  Predicate-only is also future-proof — new keys are gated automatically. */
            if (!canProcessManeuverIndex(i)) {
                continue;
            }

            // Native records are complete snapshots. Legacy/manual bus deltas
            // remain partial unless explicitly marked full. Clear absent fields
            // through the normal comparisons, without changing slot identity or
            // dirtying an identical replay.
            boolean full = d.num(p + "full", 0) == 1;
            if (d.has(p + "ver")) {
                int v = d.num(p + "ver", -1);
                if (v >= 0 && v != state.mVer[i]) {
                    state.clearManeuverSlot(i);
                    state.mVer[i] = v;
                    state.markManeuverDirty(i, State.MAN_DIR_ICON | State.MAN_DIR_TEXT);
                    state.markDirty(State.DIRTY_LANE_GUIDANCE);
                }
            }

            if (full || d.has(p + "type")) {
                int v = d.num(p + "type", -1);
                if (v != state.mType[i]) {
                    state.mType[i] = v;
                    state.markManeuverDirty(i, State.MAN_DIR_ICON);
                }
            }
            boolean anglePresent = d.has(p + "turn_angle") || d.has(p + "exit_angle");
            if (full || anglePresent) {
                String key = p + (d.has(p + "exit_angle") ? "exit_angle" : "turn_angle");
                int angle = anglePresent ? d.num(key, 1000) : -1;
                int exitAngle = anglePresent ? angle : 1000;
                if (angle != state.mTurnAngle[i] || exitAngle != state.mExitAngle[i]
                        || anglePresent != state.mTurnAnglePresent[i]) {
                    state.mTurnAngle[i] = angle;
                    state.mExitAngle[i] = exitAngle;
                    state.mTurnAnglePresent[i] = anglePresent;
                    state.markManeuverDirty(i, State.MAN_DIR_ICON);
                }
            }
            if (full || d.has(p + "z_level") || d.has(p + "zlevel")) {
                String key = p + (d.has(p + "zlevel") ? "zlevel" : "z_level");
                int v = d.num(key, -1);
                if (v != state.mZLevel[i]) {
                    state.mZLevel[i] = v;
                    state.markManeuverDirty(i, State.MAN_DIR_ICON);
                }
            }
            if (full || d.has(p + "junction_type")) {
                int v = d.num(p + "junction_type", -1);
                if (v != state.mJunctionType[i]) {
                    state.mJunctionType[i] = v;
                    state.markManeuverDirty(i, State.MAN_DIR_ICON);
                }
            }
            if (full || d.has(p + "driving_side")) {
                int v = d.num(p + "driving_side", -1);
                if (v != state.mDrivingSide[i]) {
                    state.mDrivingSide[i] = v;
                    state.markManeuverDirty(i, State.MAN_DIR_ICON);
                }
            }
            if (full || d.has(p + "distance")) {
                int v = d.num(p + "distance", -1);
                if (v != state.mDistance[i]) {
                    state.mDistance[i] = v;
                    /*
                     * MHI3 computes bargraph in the maneuver-update path (tbt_renderer updateCurrentManeuver)
                     * using distanceBetweenManeuver. Trigger a distance+bargraph refresh when this changes.
                     */
                    state.markDirty(State.DIRTY_DIST_MAN);
                }
            }
            if (full || d.has(p + "name")) {
                String v = d.str(p + "name");
                if (!strEq(state.mName[i], v)) {
                    state.mName[i] = v;
                    state.markManeuverDirty(i, State.MAN_DIR_TEXT);
                }
            }
            if (full || d.has(p + "after_road")) {
                String v = d.str(p + "after_road");
                if (!strEq(state.mAfterRoad[i], v)) {
                    state.mAfterRoad[i] = v;
                    state.markManeuverDirty(i, State.MAN_DIR_TEXT);
                }
            }
            if (full || d.has(p + "exit_info")) {
                String v = d.str(p + "exit_info");
                if (!strEq(state.mExitInfo[i], v)) {
                    state.mExitInfo[i] = v;
                    state.markManeuverDirty(i, State.MAN_DIR_TEXT);
                }
            }
            if (full || d.has(p + "junction_angles")) {
                int[] newAngles = d.intList(p + "junction_angles");
                if (!intArrayEq(state.mJunctionAngles[i], newAngles)) {
                    state.mJunctionAngles[i] = newAngles;
                    /* Side streets influence the maneuver rendering. */
                    state.markManeuverDirty(i, State.MAN_DIR_ICON);
                }
            }

        }

    }

    /**
     * Match dio_manager CRouteGuidanceUpdateProcessorImpl::isRouteGuidanceManeuverIndexGreater.
     */
    private boolean canProcessManeuverIndex(int idx) {
        if (!hasRouteUpdate) {
            return false;
        }
        if (state.maneuverOrder == null) {
            /* Null list -> allow processing. */
            return true;
        }
        if (state.maneuverOrder.length == 0) {
            /* Explicit empty list -> reject. */
            return false;
        }
        /*
         * Our C hook remaps iOS maneuver indexes into fixed slots [0..MAX_MANEUVERS-1] and applies the
         * real MHI3 index gating using the original iOS indexes. At this layer, "idx" is a slot index,
         * so comparing it to min(maneuverOrder) would be meaningless and could drop valid updates.
         */
        return true;
    }

    private static boolean strEq(String a, String b) {
        if (a == null) return b == null;
        return a.equals(b);
    }

    private static boolean intArrayEq(int[] a, int[] b) {
        if (a == b) return true;
        if (a == null || b == null) return false;
        if (a.length != b.length) return false;
        for (int i = 0; i < a.length; i++) {
            if (a[i] != b[i]) return false;
        }
        return true;
    }

    private static boolean intMatrixEq(int[][] a, int[][] b) {
        if (a == b) return true;
        if (a == null || b == null) return false;
        if (a.length != b.length) return false;
        for (int i = 0; i < a.length; i++) {
            if (!intArrayEq(a[i], b[i])) return false;
        }
        return true;
    }

    private static int[][] parseLaneAnglesMatrix(String raw) {
        if (raw == null || raw.length() == 0) return null;

        int lanes = 1;
        for (int i = 0; i < raw.length(); i++) {
            if (raw.charAt(i) == '|') lanes++;
        }

        int[][] out = new int[lanes][];
        int start = 0;
        int lane = 0;
        for (int i = 0; i <= raw.length() && lane < lanes; i++) {
            if (i == raw.length() || raw.charAt(i) == '|') {
                out[lane++] = parseCsvIntList(raw.substring(start, i));
                start = i + 1;
            }
        }
        return out;
    }

    private static int[] parseCsvIntList(String s) {
        if (s == null) return null;
        s = s.trim();
        if (s.length() == 0) return new int[0];

        int commas = 0;
        for (int i = 0; i < s.length(); i++) {
            if (s.charAt(i) == ',') commas++;
        }

        int[] out = new int[commas + 1];
        int start = 0;
        int idx = 0;
        for (int i = 0; i <= s.length() && idx < out.length; i++) {
            if (i == s.length() || s.charAt(i) == ',') {
                String part = s.substring(start, i).trim();
                if (part.length() == 0) return null;
                try {
                    out[idx++] = Integer.parseInt(part);
                } catch (Exception e) {
                    return null;
                }
                start = i + 1;
            }
        }
        return out;
    }
}
