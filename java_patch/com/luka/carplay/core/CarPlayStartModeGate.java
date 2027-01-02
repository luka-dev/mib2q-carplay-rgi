/*
 * Pre-start requestModeChange / requestUI(0) coalescing gate and serialized
 * DSI writer for CarPlay startup.
 *
 * Stock MU1316 dio_manager (CDSICarplayImpl::startService at 0x16a820 and
 * CDSICarplayImpl::requestModeChange at 0x169ed0) writes both initial modes and
 * later requestModeChange payloads into the same 44-byte struct at manager+0x244
 * after memset(0, 44).  If a mode change (e.g. RVC-off requestConstraintsChange
 * or an app-only request) reaches dio_manager while the session is still
 * starting, GET /info reads the overwritten buffer and leaves CarPlay's main
 * screen stuck on accessory for the entire session.
 *
 * While STARTING (between DSICarplay.startService and validated CarPlay
 * activation), this gate merges mode changes per resource ID (separating
 * permanent TAKE/UNTAKE base intent from independent temporary BORROW holds)
 * and per appState ID, retains at most one requestUI(0) intent separately, and
 * drains only the surviving delta once active.  Source-hold tracking and
 * session device identity remain live across FLUSHING until the last flushing
 * item finishes.  Every start, mode, UI(0) and DSI bind/unbind operation is
 * ordered through one fair FIFO writer with immutable reservations separating
 * pendingBindingEpoch from installedBindingEpoch.
 *
 * Java 1.4 / JCL Foundation 1.1 compatible.
 */
package com.luka.carplay.core;

import com.luka.carplay.framework.Log;
import java.util.ArrayList;
import org.dsi.ifc.carplay.AppStateRequest;
import org.dsi.ifc.carplay.ResourceRequest;

public final class CarPlayStartModeGate {
    private static final String TAG = "ModeGate";

    public static final int STATE_IDLE = 0;
    public static final int STATE_STARTING = 1;
    public static final int STATE_FLUSHING = 2;
    public static final int STATE_ACTIVE = 3;

    public static final int RES_MAIN_AUDIO = 1;
    public static final int RES_MAIN_SCREEN = 2;

    public static final int APP_PHONE_CALL = 1;
    public static final int APP_TURN_BY_TURN = 2;
    public static final int APP_SPEECH = 3;

    public static final int TRANSFER_TAKE = 1;
    public static final int TRANSFER_UNTAKE = 2;
    public static final int TRANSFER_BORROW = 3;
    public static final int TRANSFER_UNBORROW = 4;

    public static final int SRC_CONSTRAINT = 0;
    public static final int SRC_MU_CALL = 1;
    public static final int SRC_AUDIO_PAUSE = 2;
    public static final int SRC_OTHER = 3;
    public static final int SRC_RAW_RVC = 4;
    public static final int SRC_HFP = 5;

    private static final int HOLD_COUNT = 4; /* CONSTRAINT, MU_CALL, AUDIO_PAUSE, OTHER */
    private static final int MAX_TRACKED_RELEASE_SEQS = 64;

    private static final int OP_START = 1;
    private static final int OP_BIND = 2;
    private static final int OP_UNBIND = 3;

    public static final class ResourceSnap {
        public final int resourceId;
        public final int transferType;
        public final int transferPriority;
        public final int takeConstraint;
        public final int borrowConstraint;
        public final int unborrowConstraint;
        public final int origOwner;
        public final long submittedScreenOwnerRev;

        public ResourceSnap(
            int resourceId,
            int transferType,
            int transferPriority,
            int takeConstraint,
            int borrowConstraint,
            int unborrowConstraint,
            int origOwner,
            long submittedScreenOwnerRev
        ) {
            this.resourceId = resourceId;
            this.transferType = transferType;
            this.transferPriority = transferPriority;
            this.takeConstraint = takeConstraint;
            this.borrowConstraint = borrowConstraint;
            this.unborrowConstraint = unborrowConstraint;
            this.origOwner = origOwner;
            this.submittedScreenOwnerRev = submittedScreenOwnerRev;
        }

        public boolean sameWire(ResourceSnap other) {
            if (other == null) return false;
            return this.resourceId == other.resourceId
                && this.transferType == other.transferType
                && this.transferPriority == other.transferPriority
                && this.takeConstraint == other.takeConstraint
                && this.borrowConstraint == other.borrowConstraint
                && this.unborrowConstraint == other.unborrowConstraint;
        }

        public ResourceRequest toRequest() {
            return new ResourceRequest(
                this.resourceId,
                this.transferType,
                this.transferPriority,
                this.takeConstraint,
                this.borrowConstraint,
                this.unborrowConstraint
            );
        }
    }

    public static final class AppSnap {
        public final int appStateId;
        public final boolean state;
        public final int speechMode;

        public AppSnap(int appStateId, boolean state, int speechMode) {
            this.appStateId = appStateId;
            this.state = state;
            this.speechMode = speechMode;
        }

        public boolean sameWire(AppSnap other) {
            if (other == null) return false;
            return this.appStateId == other.appStateId
                && this.state == other.state
                && this.speechMode == other.speechMode;
        }

        public AppStateRequest toRequest() {
            return new AppStateRequest(this.appStateId, this.state, this.speechMode);
        }
    }

    public static final class LiveState {
        public final boolean seeded;
        public final boolean screenRestricted;
        public final boolean audioRestricted;
        public final boolean audioPausedOrMuted;
        public final boolean screenOwnedByDevice;

        public LiveState(
            boolean seeded,
            boolean screenRestricted,
            boolean audioRestricted,
            boolean audioPausedOrMuted,
            boolean screenOwnedByDevice
        ) {
            this.seeded = seeded;
            this.screenRestricted = screenRestricted;
            this.audioRestricted = audioRestricted;
            this.audioPausedOrMuted = audioPausedOrMuted;
            this.screenOwnedByDevice = screenOwnedByDevice;
        }
    }

    public static final class ModeBatch {
        public final ResourceSnap[] resources;
        public final AppSnap[] appStates;
        public final String reason;

        public ModeBatch(ResourceSnap[] resources, AppSnap[] appStates, String reason) {
            this.resources = resources;
            this.appStates = appStates;
            this.reason = reason;
        }
    }

    public static final class StartToken {
        public final long generation;
        public final long bindingEpoch;
        public final boolean alreadyActiveRebind;

        StartToken(long generation, long bindingEpoch, boolean alreadyActiveRebind) {
            this.generation = generation;
            this.bindingEpoch = bindingEpoch;
            this.alreadyActiveRebind = alreadyActiveRebind;
        }
    }

    public static final class SessionToken {
        public final long generation;
        public final long bindingEpoch;
        public final Object deviceKey;

        SessionToken(long generation, long bindingEpoch, Object deviceKey) {
            this.generation = generation;
            this.bindingEpoch = bindingEpoch;
            this.deviceKey = deviceKey;
        }
    }

    public static final class WriterPermit {
        final boolean reentrant;
        final int kind;
        final long seq;
        final long reservedGen;
        final long reservedEpoch;

        WriterPermit(boolean reentrant, int kind, long seq, long reservedGen, long reservedEpoch) {
            this.reentrant = reentrant;
            this.kind = kind;
            this.seq = seq;
            this.reservedGen = reservedGen;
            this.reservedEpoch = reservedEpoch;
        }
    }

    public static final class DeferResult {
        public final boolean deferred;
        public final boolean pairedQueueEligible;
        public final boolean failedImmediate;
        public final long generation;
        public final long bindingEpoch;
        public final long seq;
        public final long cancelUiRevision;

        DeferResult(
            boolean deferred,
            boolean pairedQueueEligible,
            boolean failedImmediate,
            long generation,
            long bindingEpoch,
            long seq,
            long cancelUiRevision
        ) {
            this.deferred = deferred;
            this.pairedQueueEligible = pairedQueueEligible;
            this.failedImmediate = failedImmediate;
            this.generation = generation;
            this.bindingEpoch = bindingEpoch;
            this.seq = seq;
            this.cancelUiRevision = cancelUiRevision;
        }
    }

    public interface Sink {
        /**
         * @param delayed true for flush batches and any send queued behind another
         *                writer op (caller must apply inbound ownership revision guard).
         *                false only for truly immediate inline IDLE/ACTIVE pass-through.
         */
        void sendModeChange(ModeBatch batch, boolean delayed);
        /**
         * @param capturedUrlSeq non-zero if a non-HOME pending URL was parked when this
         *                       requestUI(0) was submitted; if that URL was already
         *                       consumed before replay, skip emitting a redundant UI(0).
         */
        void sendUiZero(long capturedUrlSeq);
        LiveState probeLiveState();
        boolean isActivationStillValid(Object startDeviceKey, Object eventDeviceKey);
        void scheduleRebindCheck(long generation, long bindingEpoch);
    }

    private static final class ResourceSlot {
        final int resourceId;
        boolean hasInitial;
        ResourceSnap initial;
        boolean baselineBorrowed;
        boolean hasPendingBase;
        ResourceSnap pendingBase;
        ResourceSnap deferredExposingBase;
        final boolean[] hold = new boolean[HOLD_COUNT];
        final ResourceSnap[] holdSnap = new ResourceSnap[HOLD_COUNT];
        final boolean[] sawBorrow = new boolean[HOLD_COUNT];
        boolean holdInitialUnattributed;
        boolean cnScreenInducedAudioBorrow;
        boolean cnReconciledPending;
        boolean parkedByLiveScreenRestriction;
        boolean parkedByLiveAudioRestriction;
        boolean parkedByLiveAudioPause;
        boolean sawMuCallRelease;
        boolean sawAnyBorrow;
        boolean sawLimitedRelease;
        ResourceSnap limitedReleaseSnap;
        int limitedReleaseSource = -1;
        ResourceSnap lastRelease;
        int lastReleaseSource = -1;

        ResourceSlot(int resourceId) {
            this.resourceId = resourceId;
        }

        boolean hasAttributedHold() {
            return hold[0] || hold[1] || hold[2] || hold[3];
        }

        boolean hasAnyHold() {
            return hasAttributedHold() || holdInitialUnattributed;
        }

        ResourceSlot copy() {
            ResourceSlot c = new ResourceSlot(this.resourceId);
            c.hasInitial = this.hasInitial;
            c.initial = this.initial;
            c.baselineBorrowed = this.baselineBorrowed;
            c.hasPendingBase = this.hasPendingBase;
            c.pendingBase = this.pendingBase;
            c.deferredExposingBase = this.deferredExposingBase;
            for (int i = 0; i < HOLD_COUNT; i++) {
                c.hold[i] = this.hold[i];
                c.holdSnap[i] = this.holdSnap[i];
                c.sawBorrow[i] = this.sawBorrow[i];
            }
            c.holdInitialUnattributed = this.holdInitialUnattributed;
            c.cnScreenInducedAudioBorrow = this.cnScreenInducedAudioBorrow;
            c.cnReconciledPending = this.cnReconciledPending;
            c.parkedByLiveScreenRestriction = this.parkedByLiveScreenRestriction;
            c.parkedByLiveAudioRestriction = this.parkedByLiveAudioRestriction;
            c.parkedByLiveAudioPause = this.parkedByLiveAudioPause;
            c.sawMuCallRelease = this.sawMuCallRelease;
            c.sawAnyBorrow = this.sawAnyBorrow;
            c.sawLimitedRelease = this.sawLimitedRelease;
            c.limitedReleaseSnap = this.limitedReleaseSnap;
            c.limitedReleaseSource = this.limitedReleaseSource;
            c.lastRelease = this.lastRelease;
            c.lastReleaseSource = this.lastReleaseSource;
            return c;
        }

        ResourceSnap selectSurvivingBorrow() {
            /* Prefer strictest active source: CONSTRAINT > MU_CALL > OTHER > AUDIO_PAUSE. */
            int[] order = new int[]{SRC_CONSTRAINT, SRC_MU_CALL, SRC_OTHER, SRC_AUDIO_PAUSE};
            for (int i = 0; i < order.length; i++) {
                int s = order[i];
                if (hold[s] && holdSnap[s] != null) {
                    return holdSnap[s];
                }
            }
            if (baselineBorrowed && holdInitialUnattributed) {
                return initial;
            }
            return null;
        }
    }

    private static final class AppSlot {
        final int appStateId;
        boolean hasInitial;
        AppSnap initial;
        boolean hasPending;
        AppSnap pending;

        AppSlot(int appStateId) {
            this.appStateId = appStateId;
        }
    }

    private static final class Baton {
        final int kind;
        final long seq;
        final long reservedEpoch;

        Baton(int kind, long seq, long reservedEpoch) {
            this.kind = kind;
            this.seq = seq;
            this.reservedEpoch = reservedEpoch;
        }
    }

    private static final class DeferredBind {
        final int kind;
        final long seq;
        final long reservedEpoch;
        final Runnable action;

        DeferredBind(int kind, long seq, long reservedEpoch, Runnable action) {
            this.kind = kind;
            this.seq = seq;
            this.reservedEpoch = reservedEpoch;
            this.action = action;
        }
    }

    private static final class DeferredBase {
        final int resourceId;
        final ResourceSnap base;
        final boolean stateSeeded;
        boolean requireSeededLive;
        final boolean[] hold = new boolean[HOLD_COUNT];
        final boolean[] sawBorrow = new boolean[HOLD_COUNT];
        boolean holdInitialUnattributed;
        boolean cnScreenInducedAudioBorrow;
        boolean parkedByLiveScreenRestriction;
        boolean parkedByLiveAudioRestriction;
        boolean parkedByLiveAudioPause;
        boolean sawMuCallRelease;
        boolean hadLiveBlockAfterRelease;
        boolean sawLimitedRelease;
        int triggerReleaseSource = -1;
        boolean cnCrossResourceCandidate;

        DeferredBase(ResourceSlot slot, boolean stateSeeded) {
            this.resourceId = slot.resourceId;
            this.base = slot.deferredExposingBase;
            this.stateSeeded = stateSeeded;
            for (int i = 0; i < HOLD_COUNT; i++) {
                this.hold[i] = slot.hold[i];
                this.sawBorrow[i] = slot.sawBorrow[i];
            }
            this.holdInitialUnattributed = slot.holdInitialUnattributed;
            this.cnScreenInducedAudioBorrow = slot.cnScreenInducedAudioBorrow;
            this.parkedByLiveScreenRestriction = slot.parkedByLiveScreenRestriction;
            this.parkedByLiveAudioRestriction = slot.parkedByLiveAudioRestriction;
            this.parkedByLiveAudioPause = slot.parkedByLiveAudioPause;
            this.requireSeededLive = stateSeeded
                || slot.parkedByLiveScreenRestriction
                || slot.parkedByLiveAudioRestriction
                || slot.parkedByLiveAudioPause;
            this.sawMuCallRelease = slot.sawMuCallRelease;
            this.hadLiveBlockAfterRelease = slot.sawMuCallRelease && !slot.hold[SRC_MU_CALL];
            this.sawLimitedRelease = slot.sawLimitedRelease;
        }

        boolean hasAttributedHold() {
            return hold[0] || hold[1] || hold[2] || hold[3];
        }

        boolean hasAnyHold() {
            return hasAttributedHold() || holdInitialUnattributed;
        }
    }

    private static final class QueuedSend {
        final long seq;
        final boolean isUi;
        final ModeBatch batch;
        final long generation;
        final boolean checkGeneration;
        final long bindingEpoch;
        final boolean wasQueued;
        final boolean uiAutoRestore;
        final long uiVersion;
        final long dependsOnSeq;
        final long capturedUrlSeq;
        final long expectedCancelUiRev;

        QueuedSend(
            long seq,
            ModeBatch batch,
            long generation,
            boolean checkGeneration,
            long bindingEpoch,
            boolean wasQueued
        ) {
            this.seq = seq;
            this.isUi = false;
            this.batch = batch;
            this.generation = generation;
            this.checkGeneration = checkGeneration;
            this.bindingEpoch = bindingEpoch;
            this.wasQueued = wasQueued;
            this.uiAutoRestore = false;
            this.uiVersion = 0L;
            this.dependsOnSeq = 0L;
            this.capturedUrlSeq = 0L;
            this.expectedCancelUiRev = -1L;
        }

        QueuedSend(
            long seq,
            long generation,
            boolean checkGeneration,
            long bindingEpoch,
            boolean wasQueued,
            boolean uiAutoRestore,
            long uiVersion,
            long dependsOnSeq,
            long capturedUrlSeq,
            long expectedCancelUiRev
        ) {
            this.seq = seq;
            this.isUi = true;
            this.batch = null;
            this.generation = generation;
            this.checkGeneration = checkGeneration;
            this.bindingEpoch = bindingEpoch;
            this.wasQueued = wasQueued;
            this.uiAutoRestore = uiAutoRestore;
            this.uiVersion = uiVersion;
            this.dependsOnSeq = dependsOnSeq;
            this.capturedUrlSeq = capturedUrlSeq;
            this.expectedCancelUiRev = expectedCancelUiRev;
        }
    }

    private static final class FlushPlan {
        final long generation;
        final long bindingEpoch;
        final Object deviceKey;
        final ArrayList slots;
        final ArrayList apps;
        final ArrayList coalescedScreenReleaseSeqs;
        final long evictedStartingReleaseFloor;
        final String lastReason;
        final boolean stateSeeded;
        boolean hasExplicitMuCallPhone;
        boolean explicitMuCallPhoneActive;
        boolean built;
        boolean planDone;
        ModeBatch firstBatch;
        ModeBatch secondBatch;
        boolean firstSent;
        boolean secondSent;
        boolean hasUi;
        boolean uiAutoRestore;
        long uiIntentVersion;
        long uiCapturedUrlSeq;
        boolean uiCancelled;
        boolean uiSent;

        FlushPlan(
            long generation,
            long bindingEpoch,
            Object deviceKey,
            ArrayList slots,
            ArrayList apps,
            ArrayList coalescedScreenReleaseSeqs,
            long evictedStartingReleaseFloor,
            String lastReason,
            boolean stateSeeded,
            boolean hasExplicitMuCallPhone,
            boolean explicitMuCallPhoneActive,
            boolean hasUi,
            boolean uiAutoRestore,
            long uiIntentVersion,
            long uiCapturedUrlSeq
        ) {
            this.generation = generation;
            this.bindingEpoch = bindingEpoch;
            this.deviceKey = deviceKey;
            this.slots = slots;
            this.apps = apps;
            this.coalescedScreenReleaseSeqs = coalescedScreenReleaseSeqs;
            this.evictedStartingReleaseFloor = evictedStartingReleaseFloor;
            this.lastReason = lastReason;
            this.stateSeeded = stateSeeded;
            this.hasExplicitMuCallPhone = hasExplicitMuCallPhone;
            this.explicitMuCallPhoneActive = explicitMuCallPhoneActive;
            this.hasUi = hasUi;
            this.uiAutoRestore = uiAutoRestore;
            this.uiIntentVersion = uiIntentVersion;
            this.uiCapturedUrlSeq = uiCapturedUrlSeq;
        }
    }

    private static final class FilterResult {
        final ModeBatch primary;
        final ModeBatch followUp;

        FilterResult(ModeBatch primary, ModeBatch followUp) {
            this.primary = primary;
            this.followUp = followUp;
        }
    }

    private static final ResourceSnap[] EMPTY_RES = new ResourceSnap[0];
    private static final AppSnap[] EMPTY_APP = new AppSnap[0];

    private final Object lock = new Object();
    private final Sink sink;
    private final ArrayList queue = new ArrayList();

    private boolean writerBusy;
    private Thread writerThread;

    private int state = STATE_IDLE;
    private long nextSeq;
    private long latestResetSeq;
    private long generation;
    private long pendingBindingEpoch;
    private long installedBindingEpoch;

    /* Pending unbegun start reservation (cleared on beginStart, reset, bind/unbind, or newer start) */
    private long pendingStartSeq;
    private long pendingStartGen;
    private long pendingStartEpoch;

    /* Active session identity (preserved across STARTING and FLUSHING) */
    private long activeStartSeq;
    private long sessionBindingEpoch;
    private Object sessionDeviceKey;

    /* Per-STARTING state */
    private boolean startReturned;
    private boolean activationSeen;
    private boolean rejectedActivation;
    private long activationSignalSeq;
    private long liveStateUpdateSeq;
    private Object pendingActivationDeviceKey;
    private boolean alreadyActiveRebind;
    private boolean stateSeeded;
    private ArrayList resSlots = new ArrayList();
    private ArrayList appSlots = new ArrayList();
    private ArrayList startingScreenReleaseSeqs = new ArrayList();
    private long evictedStartingScreenReleaseSeqFloor;
    private final ArrayList failedReleaseSeqs = new ArrayList();
    private long evictedFailedReleaseSeqFloor;
    private boolean hasExplicitMuCallPhone;
    private boolean explicitMuCallPhoneActive;
    private String lastReason;
    private boolean hasPendingUi;
    private boolean pendingUiAutoRestore;
    private long pendingUiCapturedUrlSeq;
    private long uiIntentVersion;
    private long cancelUiRevision;
    private long screenHoldRevision;
    private long audioHoldRevision;
    private long otherHoldRevision;

    /* Per-FLUSHING state (retained until FLUSHING -> ACTIVE) */
    private FlushPlan pendingFlush;

    /* Outstanding permanent UNTAKE operations withheld because a hold lasted into ACTIVE */
    private ArrayList activeDeferredBases;
    private long activeDeferredGen;
    private long activeDeferredEpoch;
    private Object activeDeferredDeviceKey;
    private boolean recheckDeferredBasesPending;

    public CarPlayStartModeGate(Sink sink) {
        if (sink == null) throw new IllegalArgumentException("sink == null");
        this.sink = sink;
    }

    /** Ends the BORROW that Auto-Play Music starts a session with while the car plays. */
    public static final String REASON_START_LOAN_OVER = "auto-play, end of borrow";

    public static int classifyReason(String reason) {
        if (reason == null) return SRC_OTHER;
        if ("requestConstraintsChange".equals(reason)) return SRC_CONSTRAINT;
        if ("mainunit call active".equals(reason) || "mainunit call inactive".equals(reason)) {
            return SRC_MU_CALL;
        }
        if ("rvc off".equals(reason)) return SRC_RAW_RVC;
        if ("unborrow after activating while call active".equals(reason)) return SRC_HFP;
        if ("audio paused".equals(reason)
            || "audio paused by mute".equals(reason)
            || "Audio_Media: Paused -> Paused by mute".equals(reason)
            || "audio play".equals(reason)
            || "audio play after mute".equals(reason)
            || "Audio_Media: Borrow -> Unborrow".equals(reason)
            || REASON_START_LOAN_OVER.equals(reason)) {
            return SRC_AUDIO_PAUSE;
        }
        return SRC_OTHER;
    }

    public int getState() {
        synchronized (this.lock) {
            return this.state;
        }
    }

    public long getGeneration() {
        synchronized (this.lock) {
            return this.generation;
        }
    }

    public long getPendingBindingEpoch() {
        synchronized (this.lock) {
            return this.pendingBindingEpoch;
        }
    }

    public long getInstalledBindingEpoch() {
        synchronized (this.lock) {
            return this.installedBindingEpoch;
        }
    }

    public Object getSessionDeviceKey() {
        synchronized (this.lock) {
            if (this.state == STATE_STARTING || this.state == STATE_FLUSHING) {
                return this.sessionDeviceKey;
            }
            return null;
        }
    }

    public SessionToken getActiveSessionToken() {
        synchronized (this.lock) {
            if (this.state == STATE_STARTING || this.state == STATE_FLUSHING) {
                return new SessionToken(this.generation, this.sessionBindingEpoch, this.sessionDeviceKey);
            }
            return null;
        }
    }

    public boolean hadRejectedActivation() {
        synchronized (this.lock) {
            return this.state == STATE_STARTING && this.startReturned && this.rejectedActivation;
        }
    }

    /** Record that an activation condition (serviceStarted=true or ACTIVE device) just fired. */
    public void notifyActivationSignal() {
        synchronized (this.lock) {
            this.activationSignalSeq++;
        }
    }

    /** Re-evaluate ACTIVE deferred UNTAKE bases that were blocked only by live state after a release. */
    public void onLiveStateUpdated() {
        boolean becomeWriter = false;
        synchronized (this.lock) {
            /* Increment unconditionally before early return so in-flight ACTIVE probes
             * detect a state change that raced before hadLiveBlockAfterRelease was set. */
            this.liveStateUpdateSeq++;
            if (this.state != STATE_ACTIVE || !this.hasRecheckableDeferredBaseLocked()) {
                return;
            }
            this.recheckDeferredBasesPending = true;
            if (!this.writerBusy) {
                this.writerBusy = true;
                this.writerThread = Thread.currentThread();
                becomeWriter = true;
            }
        }
        if (becomeWriter) {
            this.drainAsWriter();
        }
    }

    public boolean isTokenCurrent(StartToken token) {
        if (token == null) return false;
        synchronized (this.lock) {
            return this.state == STATE_STARTING
                && this.generation == token.generation
                && this.sessionBindingEpoch == token.bindingEpoch
                && this.pendingBindingEpoch == token.bindingEpoch
                && this.installedBindingEpoch == token.bindingEpoch;
        }
    }

    public static ResourceSnap[] snapshotResources(ResourceRequest[] reqs, int[] origOwners, long screenOwnerRev) {
        if (reqs == null || reqs.length == 0) return EMPTY_RES;
        int count = 0;
        for (int i = 0; i < reqs.length; i++) {
            if (reqs[i] != null) count++;
        }
        if (count == 0) return EMPTY_RES;
        ResourceSnap[] out = new ResourceSnap[count];
        int idx = 0;
        for (int i = 0; i < reqs.length; i++) {
            ResourceRequest r = reqs[i];
            if (r == null) continue;
            int owner = (origOwners != null && i < origOwners.length) ? origOwners[i] : 0;
            out[idx++] = new ResourceSnap(
                r.resourceID,
                r.transferType,
                r.transferPriority,
                r.takeConstraint,
                r.borrowConstraint,
                r.unborrowConstraint,
                owner,
                screenOwnerRev
            );
        }
        return out;
    }

    public static AppSnap[] snapshotAppStates(AppStateRequest[] reqs) {
        if (reqs == null || reqs.length == 0) return EMPTY_APP;
        int count = 0;
        for (int i = 0; i < reqs.length; i++) {
            if (reqs[i] != null) count++;
        }
        if (count == 0) return EMPTY_APP;
        AppSnap[] out = new AppSnap[count];
        int idx = 0;
        for (int i = 0; i < reqs.length; i++) {
            AppStateRequest a = reqs[i];
            if (a == null) continue;
            out[idx++] = new AppSnap(a.appStateID, a.state, a.speechMode);
        }
        return out;
    }

    public static ResourceRequest[] toResourceRequests(ResourceSnap[] snaps) {
        if (snaps == null || snaps.length == 0) return new ResourceRequest[0];
        ResourceRequest[] out = new ResourceRequest[snaps.length];
        for (int i = 0; i < snaps.length; i++) {
            out[i] = snaps[i].toRequest();
        }
        return out;
    }

    public static AppStateRequest[] toAppStateRequests(AppSnap[] snaps) {
        if (snaps == null || snaps.length == 0) return new AppStateRequest[0];
        AppStateRequest[] out = new AppStateRequest[snaps.length];
        for (int i = 0; i < snaps.length; i++) {
            out[i] = snaps[i].toRequest();
        }
        return out;
    }

    /**
     * Reserve an immutable start generation/sequence and wait for the fair writer.
     * Pre-existing IDLE pass-through sends queued before this reservation stay
     * ahead of its Baton and execute before startService; any send canceled by a
     * prior session or superseded pending start (checkGeneration) is dropped.
     * Must not be called reentrantly from inside a writer callback.
     */
    public WriterPermit acquireStartPermit(String reason) {
        return acquirePermit(OP_START, reason);
    }

    /**
     * Immediately advance pendingBindingEpoch, invalidate any live or unbegun
     * start and all queued sends, and wait for the fair writer behind any single
     * currently in-flight DSI invocation so physical add/remove order is preserved.
     * Must not be called reentrantly from inside a writer callback; callers that
     * may reenter on the writer thread should use executeBind().
     */
    public WriterPermit acquireBindPermit(boolean isAdd, String reason) {
        return acquirePermit(isAdd ? OP_BIND : OP_UNBIND, reason);
    }

    /**
     * Execute a physical DSI bind/unbind in strict FIFO order relative to other
     * pending lifecycle reservations. When invoked from inside an active writer
     * callback on the same thread, defers the action behind any earlier queued
     * Baton/DeferredBind instead of bypassing it (or runs inline when no earlier
     * lifecycle operation is queued), avoiding self-deadlock while preserving
     * physical add/remove order.
     */
    public void executeBind(boolean isAdd, String reason, Runnable physicalAction) {
        int kind = isAdd ? OP_BIND : OP_UNBIND;
        long mySeq;
        long myEpoch;
        boolean runInline = false;
        Baton baton = null;
        boolean interrupted = false;

        synchronized (this.lock) {
            mySeq = ++this.nextSeq;
            this.latestResetSeq = mySeq;
            this.pendingBindingEpoch++;
            myEpoch = this.pendingBindingEpoch;
            this.pendingStartSeq = 0L;
            this.pendingStartGen = 0L;
            this.pendingStartEpoch = 0L;
            this.dropAllQueuedSendsLocked();
            this.resetLocked();

            if (this.writerBusy && this.writerThread == Thread.currentThread()) {
                if (hasQueuedLifecycleLocked()) {
                    this.queue.add(new DeferredBind(kind, mySeq, myEpoch, physicalAction));
                    return;
                }
                runInline = true;
            } else {
                baton = new Baton(kind, mySeq, myEpoch);
                this.queue.add(baton);
                while (this.writerBusy || this.queue.isEmpty() || this.queue.get(0) != baton) {
                    try {
                        this.lock.wait();
                    } catch (InterruptedException e) {
                        interrupted = true;
                    }
                }
                this.queue.remove(0);
                this.writerBusy = true;
                this.writerThread = Thread.currentThread();
            }
        }
        if (interrupted) {
            Thread.currentThread().interrupt();
        }
        WriterPermit permit = new WriterPermit(runInline, kind, mySeq, 0L, myEpoch);
        boolean succeeded = false;
        try {
            if (physicalAction != null) {
                physicalAction.run();
            }
            succeeded = true;
        } finally {
            if (!succeeded) {
                /* Drop mode/UI sends and any matching start reservation for this failed
                 * bind/unbind epoch without cancelling a newer queued rebind/start. */
                synchronized (this.lock) {
                    this.invalidateFailedBindEpochLocked(myEpoch);
                }
            }
            /* Always advance installedBindingEpoch even if physicalAction throws so
             * pendingBindingEpoch == installedBindingEpoch and later starts are not wedged. */
            this.commitBinding(permit);
            if (!runInline) {
                this.releaseWriter(permit);
            }
        }
    }

    private boolean hasQueuedLifecycleLocked() {
        for (int i = 0; i < this.queue.size(); i++) {
            Object item = this.queue.get(i);
            if (item instanceof Baton || item instanceof DeferredBind) return true;
        }
        return false;
    }

    /**
     * Commit the physical proxy bind/unbind epoch while holding a bind permit.
     */
    public void commitBinding(WriterPermit permit) {
        if (permit == null || (permit.kind != OP_BIND && permit.kind != OP_UNBIND)) return;
        synchronized (this.lock) {
            if (permit.reservedEpoch > this.installedBindingEpoch) {
                this.installedBindingEpoch = permit.reservedEpoch;
            }
            /* Drop any send stamped for an older epoch or any start that somehow preceded this bind. */
            this.dropStaleEpochQueuedSendsLocked();
        }
    }

    private WriterPermit acquirePermit(int kind, String reason) {
        Baton baton;
        long mySeq;
        long myGen;
        long myEpoch;
        boolean interrupted = false;
        synchronized (this.lock) {
            /* Enforce non-reentrancy BEFORE mutating any reservation state. */
            if (this.writerBusy && this.writerThread == Thread.currentThread()) {
                throw new IllegalStateException("nested lifecycle acquire on writer thread: kind=" + kind
                    + " reason=" + reason);
            }
            mySeq = ++this.nextSeq;
            if (kind == OP_BIND || kind == OP_UNBIND) {
                this.latestResetSeq = mySeq;
                this.pendingBindingEpoch++;
                myEpoch = this.pendingBindingEpoch;
                this.pendingStartSeq = 0L;
                this.pendingStartGen = 0L;
                this.pendingStartEpoch = 0L;
                this.dropAllQueuedSendsLocked();
                this.resetLocked();
                myGen = this.generation;
            } else {
                this.dropGenerationQueuedSendsLocked();
                if (this.state != STATE_IDLE || this.pendingFlush != null) {
                    Log.i(TAG, "invalidate state=" + this.state + " gen=" + this.generation
                        + " epoch=" + this.pendingBindingEpoch + " reason=" + reason);
                }
                this.resetLocked();
                myGen = ++this.generation;
                myEpoch = this.pendingBindingEpoch;
                this.pendingStartSeq = mySeq;
                this.pendingStartGen = myGen;
                this.pendingStartEpoch = myEpoch;
            }
            baton = new Baton(kind, mySeq, myEpoch);
            this.queue.add(baton);
            while (this.writerBusy || this.queue.isEmpty() || this.queue.get(0) != baton) {
                try {
                    this.lock.wait();
                } catch (InterruptedException e) {
                    interrupted = true;
                }
            }
            this.queue.remove(0);
            this.writerBusy = true;
            this.writerThread = Thread.currentThread();
        }
        if (interrupted) {
            Thread.currentThread().interrupt();
        }
        return new WriterPermit(false, kind, mySeq, myGen, myEpoch);
    }

    public void releaseWriter(WriterPermit permit) {
        if (permit == null || permit.reentrant) return;
        this.drainAsWriter();
    }

    /**
     * Atomically validate a start permit and enter STARTING. Returns null if the
     * start reservation was superseded by a stop, reset, bind/unbind, or newer
     * start while waiting for the writer or reading external state.
     */
    public StartToken beginStart(
        WriterPermit permit,
        ResourceSnap[] initialResources,
        AppSnap[] initialApps,
        LiveState seed,
        Object deviceKey,
        boolean alreadyActiveRebind
    ) {
        synchronized (this.lock) {
            if (permit == null
                || permit.kind != OP_START
                || permit.seq != this.pendingStartSeq
                || permit.reservedGen != this.pendingStartGen
                || permit.reservedEpoch != this.pendingStartEpoch
                || permit.reservedEpoch != this.pendingBindingEpoch
                || permit.reservedEpoch != this.installedBindingEpoch
                || this.latestResetSeq >= permit.seq) {
                Log.i(TAG, "skip superseded start permit seq="
                    + (permit != null ? permit.seq : -1L)
                    + " pendingStartSeq=" + this.pendingStartSeq
                    + " pendingEpoch=" + this.pendingBindingEpoch
                    + " installedEpoch=" + this.installedBindingEpoch);
                return null;
            }
            this.pendingStartSeq = 0L;
            this.pendingStartGen = 0L;
            this.pendingStartEpoch = 0L;
            this.state = STATE_STARTING;
            this.generation = permit.reservedGen;
            this.activeStartSeq = permit.seq;
            this.sessionBindingEpoch = permit.reservedEpoch;
            this.sessionDeviceKey = deviceKey;
            this.pendingFlush = null;
            this.startReturned = false;
            this.activationSeen = false;
            this.rejectedActivation = false;
            this.pendingActivationDeviceKey = null;
            this.alreadyActiveRebind = alreadyActiveRebind;
            this.stateSeeded = seed != null && seed.seeded;
            this.resSlots = new ArrayList();
            this.appSlots = new ArrayList();
            this.startingScreenReleaseSeqs = new ArrayList();
            this.evictedStartingScreenReleaseSeqFloor = 0L;
            this.failedReleaseSeqs.clear();
            this.evictedFailedReleaseSeqFloor = 0L;
            this.hasExplicitMuCallPhone = false;
            this.explicitMuCallPhoneActive = false;
            this.lastReason = null;
            this.hasPendingUi = false;
            this.pendingUiAutoRestore = false;
            this.pendingUiCapturedUrlSeq = 0L;

            if (initialResources != null) {
                boolean initScreenBorrowedAndRestricted = this.stateSeeded
                    && seed.screenRestricted
                    && hasInitialScreenBorrowIntent(initialResources);
                for (int i = 0; i < initialResources.length; i++) {
                    ResourceSnap snap = initialResources[i];
                    if (snap == null) continue;
                    ResourceSlot slot = getOrCreateResSlot(this.resSlots, snap.resourceId);
                    slot.hasInitial = true;
                    slot.initial = snap;
                    slot.baselineBorrowed = (snap.transferType == TRANSFER_BORROW);
                    /* Seed initial holds ONLY when the wire baseline is actually BORROW. */
                    if (slot.baselineBorrowed && this.stateSeeded) {
                        if (snap.resourceId == RES_MAIN_SCREEN && seed.screenRestricted) {
                            slot.hold[SRC_CONSTRAINT] = true;
                            slot.holdSnap[SRC_CONSTRAINT] = snap;
                        } else if (snap.resourceId == RES_MAIN_AUDIO) {
                            if (seed.audioRestricted) {
                                slot.hold[SRC_CONSTRAINT] = true;
                                slot.holdSnap[SRC_CONSTRAINT] = snap;
                            }
                            if (seed.audioPausedOrMuted) {
                                slot.hold[SRC_AUDIO_PAUSE] = true;
                                slot.holdSnap[SRC_AUDIO_PAUSE] = snap;
                            }
                        }
                    }
                    slot.holdInitialUnattributed = slot.baselineBorrowed && !slot.hasAttributedHold();
                    /* On CN, CarplayUtils emits BORROW for both SCREEN and AUDIO on a
                     * screen-restricted start when AUDIO_MEDIA is not PAUSED/PAUSED_BY_MUTE
                     * (CarPlayDSIManager.getResources overrides PAUSED/PAUSED_BY_MUTE directly
                     * with a pause-seeded BORROW before calling createResource). */
                    slot.cnScreenInducedAudioBorrow = (snap.resourceId == RES_MAIN_AUDIO)
                        && slot.baselineBorrowed
                        && snap.origOwner == 1
                        && initScreenBorrowedAndRestricted
                        && !seed.audioPausedOrMuted;
                    if (slot.cnScreenInducedAudioBorrow) {
                        /* Keep the CN screen-induced hold tracked independently of any
                         * concurrent attributed audio hold (e.g. mute or pre-existing call). */
                        slot.holdInitialUnattributed = true;
                    }
                }
            }
            if (initialApps != null) {
                for (int i = 0; i < initialApps.length; i++) {
                    AppSnap snap = initialApps[i];
                    if (snap == null) continue;
                    AppSlot slot = getOrCreateAppSlot(this.appSlots, snap.appStateId);
                    slot.hasInitial = true;
                    slot.initial = snap;
                }
            }
            /* Absorb ONLY sends queued strictly after this start's reservation and
             * belonging to its exact binding epoch, stopping at any later Baton. */
            this.absorbLeadingQueuedSendsIntoStartingLocked();
            Log.w(TAG, "start gen=" + this.generation + " epoch=" + this.sessionBindingEpoch
                + " res=" + formatResSnaps(initialResources)
                + " rebind=" + alreadyActiveRebind);
            return new StartToken(this.generation, this.sessionBindingEpoch, alreadyActiveRebind);
        }
    }

    public void completeStart(StartToken token) {
        if (token == null) return;
        boolean shouldCheckActivation = false;
        boolean shouldScheduleRebind = false;
        Object startKey = null;
        Object eventKey = null;
        long gen = token.generation;
        long epoch = token.bindingEpoch;

        long sigBefore = 0L;

        synchronized (this.lock) {
            if (this.state != STATE_STARTING
                || this.generation != gen
                || this.sessionBindingEpoch != epoch
                || this.pendingBindingEpoch != epoch) {
                return;
            }
            this.startReturned = true;
            sigBefore = this.activationSignalSeq;
            if (this.activationSeen) {
                shouldCheckActivation = true;
                startKey = this.sessionDeviceKey;
                eventKey = this.pendingActivationDeviceKey;
            } else if (this.alreadyActiveRebind) {
                shouldScheduleRebind = true;
            }
        }

        if (shouldCheckActivation) {
            if (this.validateActivationWithRetry(gen, epoch, startKey, eventKey, sigBefore, true)) {
                this.armFlush(gen, epoch, startKey, eventKey, "start-returned");
                return;
            }
            synchronized (this.lock) {
                if (this.state == STATE_STARTING
                    && this.generation == gen
                    && this.sessionBindingEpoch == epoch
                    && this.pendingBindingEpoch == epoch
                    && this.alreadyActiveRebind) {
                    /* Do not let an invalid early event suppress rebind recovery. */
                    shouldScheduleRebind = true;
                }
            }
        }

        if (shouldScheduleRebind) {
            Log.w(TAG, "already-active DSI rebind gen=" + gen + " epoch=" + epoch
                + "; scheduling next-turn readiness recheck");
            this.sink.scheduleRebindCheck(gen, epoch);
        }
    }

    public void abortStart(StartToken token, Throwable error) {
        synchronized (this.lock) {
            if (token != null
                && this.generation == token.generation
                && this.sessionBindingEpoch == token.bindingEpoch) {
                this.latestResetSeq = ++this.nextSeq;
                this.dropGenerationQueuedSendsLocked();
                this.resetLocked();
            }
        }
        Log.w(TAG, "startService threw; reset gate", error);
    }

    /**
     * Unconditional reset (stopService, serviceStarted=false, deinit).
     * Always invalidates even an unbegun start reservation and drops all queued
     * sends (including ACTIVE/IDLE sends queued behind an in-flight callback).
     */
    public void reset(String reason) {
        synchronized (this.lock) {
            this.latestResetSeq = ++this.nextSeq;
            this.pendingStartSeq = 0L;
            this.pendingStartGen = 0L;
            this.pendingStartEpoch = 0L;
            if (this.state != STATE_IDLE || this.pendingFlush != null || !this.queue.isEmpty()) {
                Log.w(TAG, "reset state=" + this.state + " gen=" + this.generation
                    + " reason=" + reason);
            }
            this.dropAllQueuedSendsLocked();
            this.resetLocked();
        }
    }

    /** Reset only if currently on the exact given (generation, bindingEpoch). */
    public void resetIfToken(long expectedGen, long expectedEpoch, String reason) {
        synchronized (this.lock) {
            if (this.state == STATE_IDLE && this.pendingFlush == null) return;
            if (this.generation != expectedGen || this.sessionBindingEpoch != expectedEpoch) return;
            this.latestResetSeq = ++this.nextSeq;
            this.pendingStartSeq = 0L;
            this.pendingStartGen = 0L;
            this.pendingStartEpoch = 0L;
            Log.i(TAG, "resetIfToken state=" + this.state + " gen=" + expectedGen
                + " reason=" + reason);
            this.dropAllQueuedSendsLocked();
            this.resetLocked();
        }
    }

    /** Reset only if STILL in STATE_STARTING on the exact given (generation, bindingEpoch). */
    public void resetIfStartingToken(long expectedGen, long expectedEpoch, String reason) {
        synchronized (this.lock) {
            if (this.state != STATE_STARTING) return;
            if (this.generation != expectedGen || this.sessionBindingEpoch != expectedEpoch) return;
            this.latestResetSeq = ++this.nextSeq;
            Log.i(TAG, "resetIfStartingToken gen=" + expectedGen + " reason=" + reason);
            this.dropGenerationQueuedSendsLocked();
            this.resetLocked();
        }
    }

    /** Cancel any pending or queued requestUI(0) and invalidate outstanding cross-thread paired tokens. */
    public void cancelPendingUi() {
        synchronized (this.lock) {
            this.hasPendingUi = false;
            this.pendingUiAutoRestore = false;
            this.pendingUiCapturedUrlSeq = 0L;
            this.uiIntentVersion++;
            this.cancelUiRevision++;
            if (this.pendingFlush != null) {
                this.pendingFlush.uiCancelled = true;
            }
            this.dropQueuedUiLocked();
        }
    }

    /** Discard any ACTIVE-carried deferred base intents if the active device changed. */
    public void clearDeferredBasesIfDeviceMismatch(Object currentDeviceKey, boolean validSelectedCarplay) {
        synchronized (this.lock) {
            if (this.activeDeferredBases == null) return;
            if (!validSelectedCarplay
                || (this.activeDeferredDeviceKey != null
                    && !this.activeDeferredDeviceKey.equals(currentDeviceKey))) {
                Log.i(TAG, "clear active deferred bases (device mismatch/lost)");
                this.activeDeferredBases = null;
                this.activeDeferredDeviceKey = null;
            }
        }
    }

    public DeferResult submitModeChange(ResourceSnap[] resources, AppSnap[] appStates, String reason) {
        ResourceSnap[] res = resources != null ? resources : EMPTY_RES;
        AppSnap[] apps = appStates != null ? appStates : EMPTY_APP;
        int source = classifyReason(reason);
        boolean becomeWriter = false;
        boolean immediateInline = false;
        long seq;
        long cancelRev;
        long resGen;
        long resEpoch;
        boolean pairedEligible;

        synchronized (this.lock) {
            seq = ++this.nextSeq;
            if (containsScreenBorrowOrTake(res)) {
                this.cancelUiRevision++;
            }
            cancelRev = this.cancelUiRevision;
            bumpHoldRevisionsLocked(res);
            if (this.state == STATE_STARTING) {
                this.mergeLocked(res, apps, reason, source, seq);
                Log.i(TAG, "defer gen=" + this.generation + " src=" + source
                    + " reason=" + reason + " res=" + formatResSnaps(res));
                return new DeferResult(true, true, false, this.generation, this.sessionBindingEpoch, seq, cancelRev);
            }
            if (this.state == STATE_FLUSHING) {
                this.applyUiCancellationFromModeLocked(res);
                this.queue.add(new QueuedSend(
                    seq,
                    new ModeBatch(res, apps, reason),
                    this.generation,
                    true,
                    this.sessionBindingEpoch,
                    true
                ));
                if (!this.writerBusy) {
                    this.writerBusy = true;
                    this.writerThread = Thread.currentThread();
                    becomeWriter = true;
                }
                pairedEligible = true;
                resGen = this.generation;
                resEpoch = this.sessionBindingEpoch;
            } else {
                boolean behindStart = (this.pendingStartSeq != 0L);
                long stampGen = behindStart ? this.pendingStartGen : this.generation;
                long stampEpoch = behindStart ? this.pendingStartEpoch : this.pendingBindingEpoch;
                boolean queued = this.writerBusy || !this.queue.isEmpty() || behindStart;
                immediateInline = !queued && !behindStart && !this.writerBusy;
                /* Stamp sends behind a pending start as generation-bound so a
                 * superseding start discards them instead of leaking in IDLE. */
                this.queue.add(new QueuedSend(
                    seq,
                    new ModeBatch(res, apps, reason),
                    stampGen,
                    behindStart,
                    stampEpoch,
                    queued
                ));
                if (!this.writerBusy) {
                    this.writerBusy = true;
                    this.writerThread = Thread.currentThread();
                    becomeWriter = true;
                }
                /* Preserve session/cancellation pairing across successful inline ACTIVE
                 * releases too; caller scopes the token to CarPlayDSIManager.requestConstraintsChange
                 * so a skipped paired UI cannot swallow a later explicit tap. */
                pairedEligible = (this.state == STATE_ACTIVE) || behindStart || queued;
                resGen = stampGen;
                resEpoch = stampEpoch;
            }
        }

        if (becomeWriter) {
            this.drainAsWriter();
        }
        boolean failedImmediate = false;
        if (immediateInline) {
            synchronized (this.lock) {
                failedImmediate = this.isReleaseFailedLocked(seq);
            }
            if (failedImmediate) {
                pairedEligible = true;
            }
        }
        return new DeferResult(false, pairedEligible, failedImmediate, resGen, resEpoch, seq, cancelRev);
    }

    public boolean submitUiZero(boolean autoRestore, long expectedGen, long expectedEpoch) {
        return this.submitUiZero(autoRestore, expectedGen, expectedEpoch, 0L, 0L, -1L);
    }

    public boolean submitUiZero(
        boolean autoRestore,
        long expectedGen,
        long expectedEpoch,
        long dependsOnSeq,
        long capturedUrlSeq
    ) {
        return this.submitUiZero(autoRestore, expectedGen, expectedEpoch, dependsOnSeq, capturedUrlSeq, -1L);
    }

    /**
     * Submit controller requestUI(0).
     * Stale autoRestore tokens (wrong gen/epoch, invalidated cancelUiRevision, or
     * failed/vetoed dependsOnSeq) are rejected in every state and never upgraded
     * to explicit taps. A pending explicit tap is never downgraded to autoRestore
     * when a later paired constraint release arrives during STARTING or FLUSHING.
     */
    public boolean submitUiZero(
        boolean autoRestore,
        long expectedGen,
        long expectedEpoch,
        long dependsOnSeq,
        long capturedUrlSeq,
        long expectedCancelUiRev
    ) {
        boolean becomeWriter = false;
        synchronized (this.lock) {
            if (autoRestore) {
                if (!isAutoRestoreTokenValidLocked(expectedGen, expectedEpoch)) {
                    Log.i(TAG, "reject stale auto ui(0) expectedGen=" + expectedGen
                        + " expectedEpoch=" + expectedEpoch
                        + " state=" + this.state + " gen=" + this.generation);
                    return false;
                }
                if (expectedCancelUiRev >= 0L && expectedCancelUiRev != this.cancelUiRevision) {
                    Log.i(TAG, "reject auto ui(0) superseded by cross-thread cancel rev=" + expectedCancelUiRev
                        + " cur=" + this.cancelUiRevision);
                    return false;
                }
                if (dependsOnSeq > 0L && consumeFailedReleaseSeqLocked(dependsOnSeq)) {
                    Log.i(TAG, "reject auto ui(0) for failed/vetoed release seq=" + dependsOnSeq);
                    return false;
                }
            }
            if (this.state == STATE_STARTING) {
                if (!this.hasPendingUi || this.pendingUiAutoRestore || !autoRestore) {
                    this.hasPendingUi = true;
                    this.pendingUiAutoRestore = autoRestore;
                    this.pendingUiCapturedUrlSeq = capturedUrlSeq;
                    this.uiIntentVersion++;
                }
                Log.i(TAG, "defer ui(0) gen=" + this.generation + " auto=" + this.pendingUiAutoRestore);
                return true;
            }
            long seq = ++this.nextSeq;
            long ver = ++this.uiIntentVersion;
            if (this.state == STATE_FLUSHING) {
                boolean hadPendingExplicit =
                    (this.pendingFlush != null && !this.pendingFlush.uiSent && this.pendingFlush.hasUi
                        && !this.pendingFlush.uiCancelled && !this.pendingFlush.uiAutoRestore)
                    || this.hasQueuedExplicitUiLocked();
                boolean effectiveAuto = autoRestore && !hadPendingExplicit;
                long effectiveDep = effectiveAuto ? dependsOnSeq : 0L;
                long effectiveUrlSeq = !autoRestore ? capturedUrlSeq
                    : (hadPendingExplicit ? this.findPendingExplicitUrlSeqLocked() : capturedUrlSeq);
                long effectiveCancelRev = effectiveAuto ? expectedCancelUiRev : -1L;
                if (this.pendingFlush != null) {
                    this.pendingFlush.uiCancelled = true;
                }
                this.dropQueuedUiLocked();
                this.queue.add(new QueuedSend(
                    seq,
                    this.generation,
                    true,
                    this.sessionBindingEpoch,
                    true,
                    effectiveAuto,
                    ver,
                    effectiveDep,
                    effectiveUrlSeq,
                    effectiveCancelRev
                ));
                if (!this.writerBusy) {
                    this.writerBusy = true;
                    this.writerThread = Thread.currentThread();
                    becomeWriter = true;
                }
            } else {
                boolean behindStart = (this.pendingStartSeq != 0L);
                long stampGen = behindStart ? this.pendingStartGen : this.generation;
                long stampEpoch = behindStart ? this.pendingStartEpoch : this.pendingBindingEpoch;
                boolean queued = this.writerBusy || !this.queue.isEmpty() || behindStart;
                /* Preserve FIFO behind a pending start so absorbOneQueuedSendLocked +
                 * mergeLocked handle intervening MAINUNIT TAKE cancellations in order. */
                boolean hadQueuedExplicit = autoRestore && !behindStart
                    && this.hasQueuedExplicitUiInScopeLocked(stampEpoch, false, stampGen);
                boolean effectiveAuto = autoRestore && !hadQueuedExplicit;
                long effectiveDep = effectiveAuto ? dependsOnSeq : 0L;
                long effectiveUrlSeq = hadQueuedExplicit
                    ? this.findPendingExplicitUrlSeqInScopeLocked(stampEpoch, behindStart, stampGen)
                    : capturedUrlSeq;
                long effectiveCancelRev = effectiveAuto ? expectedCancelUiRev : -1L;
                if (hadQueuedExplicit) {
                    this.dropQueuedUiInScopeLocked(stampEpoch, behindStart, stampGen);
                }
                this.queue.add(new QueuedSend(
                    seq,
                    stampGen,
                    behindStart,
                    stampEpoch,
                    queued,
                    effectiveAuto,
                    ver,
                    effectiveDep,
                    effectiveUrlSeq,
                    effectiveCancelRev
                ));
                if (!this.writerBusy) {
                    this.writerBusy = true;
                    this.writerThread = Thread.currentThread();
                    becomeWriter = true;
                }
            }
        }
        if (becomeWriter) {
            this.drainAsWriter();
        }
        return false;
    }

    private boolean isAutoRestoreTokenValidLocked(long expectedGen, long expectedEpoch) {
        if (this.state == STATE_STARTING || this.state == STATE_FLUSHING) {
            return expectedGen == this.generation
                && (expectedEpoch < 0L || expectedEpoch == this.sessionBindingEpoch);
        }
        if (this.pendingStartSeq != 0L) {
            return expectedGen == this.pendingStartGen
                && (expectedEpoch < 0L || expectedEpoch == this.pendingStartEpoch);
        }
        if (this.state == STATE_ACTIVE) {
            return expectedGen == this.generation
                && (expectedEpoch < 0L || expectedEpoch == this.pendingBindingEpoch);
        }
        return false;
    }

    public void onDeviceActivated(Object eventDeviceKey) {
        long gen;
        long epoch;
        long sigBefore;
        Object startKey;
        synchronized (this.lock) {
            if (this.state != STATE_STARTING) return;
            gen = this.generation;
            epoch = this.sessionBindingEpoch;
            startKey = this.sessionDeviceKey;
            sigBefore = this.activationSignalSeq;
            /* Reject known mismatched device key before caching or probing. */
            if (startKey != null && eventDeviceKey != null && !startKey.equals(eventDeviceKey)) {
                Log.i(TAG, "ignore mismatched deviceActivated gen=" + gen);
                return;
            }
            if (!this.startReturned) {
                /* Preserve already-cached matching evidence against a later null/weak event. */
                boolean alreadyMatched = this.activationSeen
                    && startKey != null
                    && startKey.equals(this.pendingActivationDeviceKey);
                if (!alreadyMatched || (startKey != null && startKey.equals(eventDeviceKey))) {
                    this.activationSeen = true;
                    this.pendingActivationDeviceKey = eventDeviceKey;
                }
                return;
            }
        }
        if (!this.validateActivationWithRetry(gen, epoch, startKey, eventDeviceKey, sigBefore, false)) {
            Log.i(TAG, "ignore stale/invalid deviceActivated gen=" + gen);
            return;
        }
        this.armFlush(gen, epoch, startKey, eventDeviceKey, "deviceActivated");
    }

    private boolean validateActivationWithRetry(
        long gen,
        long epoch,
        Object startKey,
        Object eventDeviceKey,
        long sigBefore,
        boolean clearCachedOnReject
    ) {
        for (int attempt = 0; attempt < 4; attempt++) {
            boolean valid = false;
            try {
                valid = this.sink.isActivationStillValid(startKey, eventDeviceKey);
            } catch (Throwable t) {
                valid = false;
            }
            if (valid) {
                return true;
            }
            synchronized (this.lock) {
                if (this.state != STATE_STARTING
                    || this.generation != gen
                    || this.sessionBindingEpoch != epoch
                    || this.pendingBindingEpoch != epoch) {
                    return false;
                }
                if (this.activationSignalSeq != sigBefore) {
                    sigBefore = this.activationSignalSeq;
                    continue;
                }
                if (clearCachedOnReject) {
                    this.activationSeen = false;
                    this.pendingActivationDeviceKey = null;
                }
                this.rejectedActivation = true;
                return false;
            }
        }
        synchronized (this.lock) {
            if (this.state == STATE_STARTING
                && this.generation == gen
                && this.sessionBindingEpoch == epoch
                && this.pendingBindingEpoch == epoch) {
                if (clearCachedOnReject) {
                    this.activationSeen = false;
                    this.pendingActivationDeviceKey = null;
                }
                this.rejectedActivation = true;
            }
        }
        return false;
    }

    public void onRebindCheck(long expectedGen, long expectedEpoch, boolean stillActive, boolean stillActivating) {
        Object startKey;
        synchronized (this.lock) {
            if (this.state != STATE_STARTING
                || !this.startReturned
                || !this.alreadyActiveRebind
                || this.generation != expectedGen
                || this.sessionBindingEpoch != expectedEpoch
                || this.pendingBindingEpoch != expectedEpoch) {
                return;
            }
            startKey = this.sessionDeviceKey;
        }
        boolean valid = false;
        if (stillActive) {
            try {
                valid = this.sink.isActivationStillValid(startKey, startKey);
            } catch (Throwable t) {
                valid = false;
            }
        }
        if (valid) {
            this.armFlush(expectedGen, expectedEpoch, startKey, startKey, "rebind-active");
        } else if (stillActivating) {
            synchronized (this.lock) {
                if (this.state == STATE_STARTING
                    && this.generation == expectedGen
                    && this.sessionBindingEpoch == expectedEpoch) {
                    this.alreadyActiveRebind = false;
                }
            }
            Log.i(TAG, "rebind gen=" + expectedGen + " now ACTIVATING; waiting for deviceActivated");
        } else {
            this.resetIfStartingToken(expectedGen, expectedEpoch, "rebind-target-lost");
        }
    }

    private void armFlush(
        long expectedGen,
        long expectedEpoch,
        Object startKey,
        Object validatedEventKey,
        String cause
    ) {
        boolean becomeWriter = false;
        synchronized (this.lock) {
            if (this.state != STATE_STARTING
                || !this.startReturned
                || this.generation != expectedGen
                || this.sessionBindingEpoch != expectedEpoch
                || this.pendingBindingEpoch != expectedEpoch) {
                return;
            }
            if (this.sessionDeviceKey != null && startKey != null && !this.sessionDeviceKey.equals(startKey)) {
                return;
            }
            /* Pin the first validated non-null activation identity when start key was absent. */
            if (this.sessionDeviceKey == null && validatedEventKey != null) {
                this.sessionDeviceKey = validatedEventKey;
            }
            if (!hasAnyPendingWorkLocked()) {
                this.state = STATE_ACTIVE;
                this.clearStartingLocked();
                this.sessionDeviceKey = null;
                Log.w(TAG, "activate gen=" + expectedGen + " cause=" + cause + " pending=none");
                return;
            }
            this.state = STATE_FLUSHING;
            /* Preserve sessionDeviceKey, slots, and explicit PHONE state across FLUSHING. */
            this.pendingFlush = new FlushPlan(
                expectedGen,
                expectedEpoch,
                this.sessionDeviceKey,
                this.resSlots,
                this.appSlots,
                this.startingScreenReleaseSeqs,
                this.evictedStartingScreenReleaseSeqFloor,
                this.lastReason,
                this.stateSeeded,
                this.hasExplicitMuCallPhone,
                this.explicitMuCallPhoneActive,
                this.hasPendingUi,
                this.pendingUiAutoRestore,
                this.uiIntentVersion,
                this.pendingUiCapturedUrlSeq
            );
            this.clearStartingLocked();
            Log.w(TAG, "activate gen=" + expectedGen + " cause=" + cause + " -> FLUSHING");
            if (!this.writerBusy) {
                this.writerBusy = true;
                this.writerThread = Thread.currentThread();
                becomeWriter = true;
            }
        }
        if (becomeWriter) {
            this.drainAsWriter();
        }
    }

    private boolean hasAnyPendingWorkLocked() {
        if (this.hasPendingUi) return true;
        for (int i = 0; i < this.resSlots.size(); i++) {
            ResourceSlot slot = (ResourceSlot)this.resSlots.get(i);
            if (slot.hasPendingBase || slot.sawAnyBorrow || slot.lastRelease != null || slot.sawLimitedRelease) {
                return true;
            }
        }
        for (int i = 0; i < this.appSlots.size(); i++) {
            AppSlot slot = (AppSlot)this.appSlots.get(i);
            if (slot.hasPending) return true;
        }
        return false;
    }

    private boolean isFlushPlanCurrentLocked(FlushPlan fp) {
        return fp != null
            && this.pendingFlush == fp
            && this.state == STATE_FLUSHING
            && fp.generation == this.generation
            && fp.bindingEpoch == this.sessionBindingEpoch
            && fp.bindingEpoch == this.installedBindingEpoch
            && fp.bindingEpoch == this.pendingBindingEpoch;
    }

    private boolean safeIsActivationValid(Object key) {
        try {
            return this.sink.isActivationStillValid(key, key);
        } catch (Throwable t) {
            return false;
        }
    }

    private void drainAsWriter() {
        try {
            while (true) {
                FlushPlan planToBuild = null;
                FlushPlan planForFirst = null;
                FlushPlan planForSecond = null;
                FlushPlan planForUi = null;
                DeferredBind bindToRun = null;
                QueuedSend queuedToRun = null;
                boolean runRecheckDeferred = false;

                synchronized (this.lock) {
                    if (this.state == STATE_FLUSHING && this.pendingFlush != null && !this.pendingFlush.planDone) {
                        FlushPlan fp = this.pendingFlush;
                        if (!isFlushPlanCurrentLocked(fp)) {
                            this.pendingFlush = null;
                            this.sessionDeviceKey = null;
                            this.state = STATE_IDLE;
                            continue;
                        }
                        if (!fp.built) {
                            planToBuild = fp;
                        } else if (!fp.firstSent && fp.firstBatch != null) {
                            planForFirst = fp;
                        } else if (!fp.secondSent && fp.secondBatch != null) {
                            planForSecond = fp;
                        } else if (!fp.uiSent && fp.hasUi && !fp.uiCancelled
                            && this.uiIntentVersion == fp.uiIntentVersion) {
                            planForUi = fp;
                        } else {
                            /* Initial FlushPlan batches finished; retain pendingFlush while
                             * draining queued FLUSHING items so hold tracking stays live. */
                            fp.planDone = true;
                            continue;
                        }
                    } else if (!this.queue.isEmpty()) {
                        Object head = this.queue.get(0);
                        if (head instanceof Baton) {
                            if (this.state == STATE_FLUSHING) {
                                this.transitionFlushingToActiveLocked();
                            }
                            this.writerBusy = false;
                            this.writerThread = null;
                            this.lock.notifyAll();
                            return;
                        }
                        if (head instanceof DeferredBind) {
                            this.queue.remove(0);
                            bindToRun = (DeferredBind)head;
                        } else {
                            this.queue.remove(0);
                            QueuedSend qs = (QueuedSend)head;
                            if (qs.seq <= this.latestResetSeq) {
                                continue;
                            }
                            if (this.state == STATE_STARTING) {
                                this.absorbOneQueuedSendLocked(qs);
                                continue;
                            }
                            if (qs.bindingEpoch != this.installedBindingEpoch) {
                                continue;
                            }
                            if (qs.checkGeneration && qs.generation != this.generation) {
                                continue;
                            }
                            queuedToRun = qs;
                        }
                    } else if (this.state == STATE_ACTIVE && this.recheckDeferredBasesPending
                        && this.activeDeferredBases != null) {
                        this.recheckDeferredBasesPending = false;
                        runRecheckDeferred = true;
                    } else {
                        if (this.state == STATE_FLUSHING) {
                            this.transitionFlushingToActiveLocked();
                            Log.i(TAG, "flush complete gen=" + this.generation + " -> ACTIVE");
                            if (this.recheckDeferredBasesPending && this.activeDeferredBases != null) {
                                continue;
                            }
                        }
                        this.recheckDeferredBasesPending = false;
                        this.writerBusy = false;
                        this.writerThread = null;
                        this.lock.notifyAll();
                        return;
                    }
                }

                if (bindToRun != null) {
                    WriterPermit dp = new WriterPermit(true, bindToRun.kind, bindToRun.seq, 0L, bindToRun.reservedEpoch);
                    boolean succeeded = false;
                    try {
                        if (bindToRun.action != null) {
                            bindToRun.action.run();
                        }
                        succeeded = true;
                    } catch (Throwable t) {
                        Log.w(TAG, "deferred bind action failed epoch=" + bindToRun.reservedEpoch, t);
                    } finally {
                        if (!succeeded) {
                            synchronized (this.lock) {
                                this.invalidateFailedBindEpochLocked(bindToRun.reservedEpoch);
                            }
                        }
                        this.commitBinding(dp);
                    }
                    continue;
                }

                if (planToBuild != null) {
                    boolean valid = safeIsActivationValid(planToBuild.deviceKey);
                    LiveState live = valid ? safeProbeLiveState() : null;
                    synchronized (this.lock) {
                        if (!isFlushPlanCurrentLocked(planToBuild)) continue;
                        if (!valid) {
                            Log.i(TAG, "abort flush (target changed/inactive) gen=" + planToBuild.generation);
                            this.latestResetSeq = ++this.nextSeq;
                            this.dropAllQueuedSendsLocked();
                            this.resetLocked();
                            continue;
                        }
                        buildFlushBatchesLocked(planToBuild, live);
                        planToBuild.built = true;
                    }
                    continue;
                }

                if (planForFirst != null || planForSecond != null) {
                    FlushPlan fp = planForFirst != null ? planForFirst : planForSecond;
                    boolean isFirst = (planForFirst != null);
                    ModeBatch candidate;
                    long sRevBefore;
                    long aRevBefore;
                    long oRevBefore;
                    boolean watchS = false;
                    boolean watchA = false;
                    boolean watchO = false;
                    synchronized (this.lock) {
                        candidate = isFirst ? fp.firstBatch : fp.secondBatch;
                        if (candidate != null) {
                            for (int i = 0; i < candidate.resources.length; i++) {
                                if (candidate.resources[i] == null) continue;
                                int rid = candidate.resources[i].resourceId;
                                if (rid == RES_MAIN_SCREEN) watchS = true;
                                else if (rid == RES_MAIN_AUDIO) watchA = true;
                                else watchO = true;
                            }
                        }
                        if (watchA) {
                            ResourceSlot aSlot = findResSlot(fp.slots, RES_MAIN_AUDIO);
                            if (aSlot != null && aSlot.cnReconciledPending) {
                                watchS = true;
                            }
                        }
                        sRevBefore = this.screenHoldRevision;
                        aRevBefore = this.audioHoldRevision;
                        oRevBefore = this.otherHoldRevision;
                    }
                    boolean valid = safeIsActivationValid(fp.deviceKey);
                    LiveState live = valid ? safeProbeLiveState() : null;
                    ModeBatch batch = null;
                    synchronized (this.lock) {
                        if (!isFlushPlanCurrentLocked(fp)) continue;
                        if (!valid) {
                            Log.i(TAG, "abort flush batch (target changed/inactive) gen=" + fp.generation);
                            this.latestResetSeq = ++this.nextSeq;
                            this.dropAllQueuedSendsLocked();
                            this.resetLocked();
                            continue;
                        }
                        if (hasHoldRevChangedLocked(sRevBefore, aRevBefore, oRevBefore, watchS, watchA, watchO)) {
                            /* A relevant BORROW arrived while probing; loop to re-probe live state. */
                            continue;
                        }
                        if (isFirst) {
                            if (fp.firstSent || fp.firstBatch == null) continue;
                            fp.firstSent = true;
                            batch = revalidatePlannedBatchLocked(fp, fp.firstBatch, live, true, 0L, -1);
                        } else {
                            if (fp.secondSent || fp.secondBatch == null) continue;
                            fp.secondSent = true;
                            batch = revalidatePlannedBatchLocked(fp, fp.secondBatch, live, true, 0L, -1);
                        }
                    }
                    if (batch == null) {
                        continue;
                    }
                    try {
                        this.sink.sendModeChange(batch, true);
                        synchronized (this.lock) {
                            if (isFlushPlanCurrentLocked(fp)) {
                                clearCnReconciledAfterSendLocked(fp, batch.resources);
                            }
                        }
                    } catch (Throwable t) {
                        Log.w(TAG, "flush sendModeChange failed isFirst=" + isFirst
                            + " reason=" + batch.reason, t);
                        synchronized (this.lock) {
                            if (isFlushPlanCurrentLocked(fp)) {
                                restoreCnReconciledOnThrowLocked(fp, batch.resources);
                                if (isFirst) {
                                    if (containsScreen(batch.resources)) {
                                        /* Cancel only this plan's UI and dependent queued auto-restore UI;
                                         * do NOT bump shared uiIntentVersion so newer explicit taps or
                                         * newer paired restores survive. */
                                        fp.uiCancelled = true;
                                        this.markFailedFlushPlanReleasesLocked(fp);
                                        this.cancelDependentQueuedAutoUiLocked(0L);
                                    }
                                    if (fp.secondBatch != null) {
                                        fp.secondBatch = removeDependentResources(fp.secondBatch, batch);
                                    }
                                } else if (containsScreen(batch.resources)) {
                                    fp.uiCancelled = true;
                                    this.markFailedFlushPlanReleasesLocked(fp);
                                    this.cancelDependentQueuedAutoUiLocked(0L);
                                }
                            }
                        }
                    }
                    continue;
                }

                if (planForUi != null) {
                    boolean valid = safeIsActivationValid(planForUi.deviceKey);
                    LiveState live = valid ? safeProbeLiveState() : null;
                    boolean allow = false;
                    boolean auto = false;
                    long urlSeq = 0L;
                    synchronized (this.lock) {
                        if (!isFlushPlanCurrentLocked(planForUi)) continue;
                        if (!valid) {
                            Log.i(TAG, "abort flush ui(0) (target changed/inactive) gen=" + planForUi.generation);
                            this.latestResetSeq = ++this.nextSeq;
                            this.dropAllQueuedSendsLocked();
                            this.resetLocked();
                            continue;
                        }
                        planForUi.uiSent = true;
                        auto = planForUi.uiAutoRestore;
                        urlSeq = planForUi.uiCapturedUrlSeq;
                        if (!planForUi.uiCancelled
                            && this.uiIntentVersion == planForUi.uiIntentVersion
                            && !hasSurvivingScreenHoldLocked(planForUi.slots)
                            && !hasQueuedBorrowLocked(RES_MAIN_SCREEN)) {
                            allow = evaluateUiLivePolicy(auto, live);
                        }
                    }
                    if (allow) {
                        Log.i(TAG, "flush ui(0) gen=" + planForUi.generation + " auto=" + auto);
                        try {
                            this.sink.sendUiZero(urlSeq);
                        } catch (Throwable t) {
                            Log.w(TAG, "flush ui(0) failed", t);
                        }
                    } else {
                        Log.i(TAG, "skip stale/restricted ui(0) gen=" + planForUi.generation
                            + " auto=" + auto);
                    }
                    continue;
                }

                if (queuedToRun != null) {
                    executeQueuedSend(queuedToRun);
                } else if (runRecheckDeferred) {
                    recheckActiveDeferredBasesAsWriter();
                }
            }
        } finally {
            synchronized (this.lock) {
                if (this.writerThread == Thread.currentThread()) {
                    if (this.state == STATE_FLUSHING
                        && (this.pendingFlush == null || this.pendingFlush.planDone)
                        && (this.queue.isEmpty() || this.queue.get(0) instanceof Baton)) {
                        this.transitionFlushingToActiveLocked();
                    }
                    this.writerBusy = false;
                    this.writerThread = null;
                    this.lock.notifyAll();
                }
            }
        }
    }

    private void executeQueuedSend(QueuedSend qs) {
        if (qs.isUi) {
            boolean needFlushCheck;
            FlushPlan fp = null;
            Object devKey = null;
            synchronized (this.lock) {
                needFlushCheck = qs.checkGeneration && this.state == STATE_FLUSHING;
                if (needFlushCheck) {
                    fp = this.pendingFlush;
                    devKey = this.sessionDeviceKey;
                }
            }
            boolean valid = true;
            LiveState live = null;
            if (needFlushCheck) {
                valid = safeIsActivationValid(devKey);
                if (valid) live = safeProbeLiveState();
            } else if (qs.uiAutoRestore) {
                live = safeProbeLiveState();
            }
            boolean allow = false;
            synchronized (this.lock) {
                if (qs.seq <= this.latestResetSeq || qs.bindingEpoch != this.installedBindingEpoch) {
                    return;
                }
                if (qs.checkGeneration) {
                    if (!valid || !isFlushPlanCurrentLocked(fp) || qs.generation != this.generation) {
                        if (needFlushCheck && !valid && isFlushPlanCurrentLocked(fp)) {
                            this.latestResetSeq = ++this.nextSeq;
                            this.dropAllQueuedSendsLocked();
                            this.resetLocked();
                        }
                        return;
                    }
                } else if (qs.uiAutoRestore && !isAutoRestoreTokenValidLocked(qs.generation, qs.bindingEpoch)) {
                    return;
                }
                if (qs.uiVersion != this.uiIntentVersion) {
                    return;
                }
                if (qs.uiAutoRestore && qs.expectedCancelUiRev >= 0L
                    && qs.expectedCancelUiRev != this.cancelUiRevision) {
                    return;
                }
                if (qs.uiAutoRestore && qs.dependsOnSeq > 0L && consumeFailedReleaseSeqLocked(qs.dependsOnSeq)) {
                    return;
                }
                if (qs.uiAutoRestore || needFlushCheck) {
                    if (fp != null && hasSurvivingScreenHoldLocked(fp.slots)) {
                        return;
                    }
                    allow = evaluateUiLivePolicy(qs.uiAutoRestore, live);
                } else {
                    allow = true;
                }
            }
            if (allow) {
                try {
                    this.sink.sendUiZero(qs.capturedUrlSeq);
                } catch (Throwable t) {
                    Log.w(TAG, "sendUiZero failed", t);
                }
            }
            return;
        }

        /* Queued mode change */
        boolean inFlushing;
        FlushPlan fp = null;
        Object devKey = null;
        synchronized (this.lock) {
            inFlushing = qs.checkGeneration && this.state == STATE_FLUSHING;
            if (inFlushing) {
                fp = this.pendingFlush;
                devKey = this.sessionDeviceKey;
            }
        }
        if (inFlushing) {
            boolean watchS = false;
            boolean watchA = false;
            boolean watchO = false;
            for (int i = 0; i < qs.batch.resources.length; i++) {
                if (qs.batch.resources[i] == null) continue;
                int rid = qs.batch.resources[i].resourceId;
                if (rid == RES_MAIN_SCREEN) watchS = true;
                else if (rid == RES_MAIN_AUDIO) watchA = true;
                else watchO = true;
            }
            int batchSrc = classifyReason(qs.batch.reason);
            FilterResult fr;
            ArrayList savedSlots;
            while (true) {
                long sRevBefore;
                long aRevBefore;
                long oRevBefore;
                boolean effWatchS = watchS;
                synchronized (this.lock) {
                    if (watchA && isFlushPlanCurrentLocked(fp)) {
                        ResourceSlot aSlot = findResSlot(fp.slots, RES_MAIN_AUDIO);
                        if (aSlot != null && (aSlot.cnScreenInducedAudioBorrow || aSlot.cnReconciledPending)) {
                            effWatchS = true;
                        }
                    }
                    sRevBefore = this.screenHoldRevision;
                    aRevBefore = this.audioHoldRevision;
                    oRevBefore = this.otherHoldRevision;
                }
                boolean valid = safeIsActivationValid(devKey);
                LiveState live = valid ? safeProbeLiveState() : null;
                synchronized (this.lock) {
                    if (!valid || !isFlushPlanCurrentLocked(fp)
                        || qs.seq <= this.latestResetSeq
                        || qs.generation != this.generation) {
                        if (!valid && isFlushPlanCurrentLocked(fp)) {
                            this.latestResetSeq = ++this.nextSeq;
                            this.dropAllQueuedSendsLocked();
                            this.resetLocked();
                        }
                        return;
                    }
                    if (hasHoldRevChangedLocked(sRevBefore, aRevBefore, oRevBefore, effWatchS, watchA, watchO)) {
                        continue;
                    }
                    savedSlots = copySlots(fp.slots);
                    boolean hadScreenRelease = containsScreenUnborrow(qs.batch.resources);
                    fr = filterFlushingModeLocked(fp, qs.batch, live);
                    if (fr.primary != null) {
                        ModeBatch stripped = revalidatePlannedBatchLocked(fp, fr.primary, live, false, qs.seq, -1);
                        fr = new FilterResult(stripped, fr.followUp);
                    }
                    if (hadScreenRelease && (fr.primary == null || !containsScreenUnborrow(fr.primary.resources))) {
                        this.markFailedReleaseSeqLocked(qs.seq);
                        this.cancelDependentQueuedAutoUiLocked(qs.seq);
                    }
                    break;
                }
            }
            if (fr.primary != null) {
                try {
                    this.sink.sendModeChange(fr.primary, true);
                    synchronized (this.lock) {
                        if (isFlushPlanCurrentLocked(fp)) {
                            clearCnReconciledAfterSendLocked(fp, fr.primary.resources);
                        }
                    }
                } catch (Throwable t) {
                    Log.w(TAG, "flushing queued sendModeChange failed reason=" + fr.primary.reason, t);
                    synchronized (this.lock) {
                        if (isFlushPlanCurrentLocked(fp)) {
                            /* Restore slot holds/deferredExposingBase so failed release does
                             * not clear a blocking hold, record failed outcome for late paired UI,
                             * and cancel dependent auto-restore UI. */
                            fp.slots.clear();
                            fp.slots.addAll(savedSlots);
                            if (containsScreen(fr.primary.resources)) {
                                if (containsScreenUnborrow(fr.primary.resources)) {
                                    this.markFailedReleaseSeqLocked(qs.seq);
                                }
                                if (fp.hasUi && fp.uiAutoRestore) {
                                    fp.uiCancelled = true;
                                }
                                this.cancelDependentQueuedAutoUiLocked(qs.seq);
                            }
                        }
                    }
                    return;
                }
            }
            if (fr.followUp != null) {
                ModeBatch followBatch;
                while (true) {
                    long sRev2;
                    long aRev2;
                    long oRev2;
                    boolean fwS = false;
                    boolean fwA = false;
                    boolean fwO = false;
                    synchronized (this.lock) {
                        for (int i = 0; i < fr.followUp.resources.length; i++) {
                            if (fr.followUp.resources[i] == null) continue;
                            int rid = fr.followUp.resources[i].resourceId;
                            if (rid == RES_MAIN_SCREEN) fwS = true;
                            else if (rid == RES_MAIN_AUDIO) fwA = true;
                            else fwO = true;
                        }
                        if (fwA && isFlushPlanCurrentLocked(fp)) {
                            ResourceSlot aSlot = findResSlot(fp.slots, RES_MAIN_AUDIO);
                            if (aSlot != null && aSlot.cnReconciledPending) fwS = true;
                        }
                        sRev2 = this.screenHoldRevision;
                        aRev2 = this.audioHoldRevision;
                        oRev2 = this.otherHoldRevision;
                    }
                    boolean valid2 = safeIsActivationValid(devKey);
                    LiveState live2 = valid2 ? safeProbeLiveState() : null;
                    synchronized (this.lock) {
                        if (!valid2 || !isFlushPlanCurrentLocked(fp)) {
                            if (!valid2 && isFlushPlanCurrentLocked(fp)) {
                                this.latestResetSeq = ++this.nextSeq;
                                this.dropAllQueuedSendsLocked();
                                this.resetLocked();
                            }
                            return;
                        }
                        if (hasHoldRevChangedLocked(sRev2, aRev2, oRev2, fwS, fwA, fwO)) {
                            continue;
                        }
                        followBatch = revalidatePlannedBatchLocked(fp, fr.followUp, live2, false, qs.seq, batchSrc);
                        break;
                    }
                }
                if (followBatch != null) {
                    try {
                        this.sink.sendModeChange(followBatch, true);
                        synchronized (this.lock) {
                            if (isFlushPlanCurrentLocked(fp)) {
                                clearCnReconciledAfterSendLocked(fp, followBatch.resources);
                            }
                        }
                    } catch (Throwable t) {
                        Log.w(TAG, "flushing followup sendModeChange failed reason=" + followBatch.reason, t);
                        synchronized (this.lock) {
                            if (isFlushPlanCurrentLocked(fp)) {
                                restoreCnReconciledOnThrowLocked(fp, followBatch.resources);
                                if (containsScreen(followBatch.resources)) {
                                    if (containsScreenUnborrow(qs.batch.resources)) {
                                        this.markFailedReleaseSeqLocked(qs.seq);
                                    }
                                    this.cancelDependentQueuedAutoUiLocked(qs.seq);
                                }
                            }
                        }
                    }
                }
            }
            return;
        }

        boolean wasActive;
        synchronized (this.lock) {
            if (qs.seq <= this.latestResetSeq || qs.bindingEpoch != this.installedBindingEpoch) {
                return;
            }
            wasActive = (this.state == STATE_ACTIVE && this.activeDeferredBases != null);
        }
        try {
            this.sink.sendModeChange(qs.batch, qs.wasQueued);
        } catch (Throwable t) {
            Log.w(TAG, "sendModeChange failed delayed=" + qs.wasQueued
                + " reason=" + qs.batch.reason, t);
            synchronized (this.lock) {
                if (qs.bindingEpoch == this.installedBindingEpoch
                    && containsScreenUnborrow(qs.batch.resources)) {
                    this.markFailedReleaseSeqLocked(qs.seq);
                }
            }
            return;
        }
        if (wasActive) {
            this.applyActiveDeferredBasesAfterSend(qs);
        }
    }

    private static boolean evaluateUiLivePolicy(boolean autoRestore, LiveState live) {
        if (autoRestore) {
            /* Never allow an automatic restore when the live state probe failed or is unseeded. */
            return live != null && live.seeded && !live.screenRestricted && live.screenOwnedByDevice;
        }
        if (live != null && live.seeded && live.screenRestricted) {
            return false;
        }
        return true;
    }

    private static boolean hasSurvivingScreenHoldLocked(ArrayList slots) {
        if (slots == null) return false;
        for (int i = 0; i < slots.size(); i++) {
            ResourceSlot s = (ResourceSlot)slots.get(i);
            if (s.resourceId == RES_MAIN_SCREEN && s.hasAnyHold()) {
                return true;
            }
        }
        return false;
    }

    private static boolean containsScreen(ResourceSnap[] snaps) {
        if (snaps == null) return false;
        for (int i = 0; i < snaps.length; i++) {
            if (snaps[i].resourceId == RES_MAIN_SCREEN) return true;
        }
        return false;
    }

    private static ModeBatch removeDependentResources(ModeBatch second, ModeBatch failedFirst) {
        ArrayList kept = new ArrayList();
        for (int i = 0; i < second.resources.length; i++) {
            ResourceSnap r = second.resources[i];
            boolean dep = false;
            for (int j = 0; j < failedFirst.resources.length; j++) {
                if (failedFirst.resources[j].resourceId == r.resourceId) {
                    dep = true;
                    break;
                }
            }
            if (!dep) kept.add(r);
        }
        if (kept.isEmpty() && second.appStates.length == 0) return null;
        return new ModeBatch(toSnapArray(kept), second.appStates, second.reason);
    }

    private LiveState safeProbeLiveState() {
        try {
            return this.sink.probeLiveState();
        } catch (Throwable t) {
            Log.w(TAG, "probeLiveState failed", t);
            return null;
        }
    }

    private void mergeLocked(ResourceSnap[] res, AppSnap[] apps, String reason, int source, long seq) {
        boolean contributed = false;
        for (int i = 0; i < res.length; i++) {
            ResourceSnap r = res[i];
            if (r == null) continue;
            ResourceSlot slot = getOrCreateResSlot(this.resSlots, r.resourceId);
            if (r.transferType == TRANSFER_TAKE || r.transferType == TRANSFER_UNTAKE) {
                if (slot.hasInitial
                    && (slot.initial.transferType == TRANSFER_TAKE
                        || slot.initial.transferType == TRANSFER_UNTAKE)
                    && r.sameWire(slot.initial)) {
                    slot.hasPendingBase = false;
                    slot.pendingBase = null;
                } else {
                    slot.hasPendingBase = true;
                    slot.pendingBase = r;
                    contributed = true;
                }
                if (r.resourceId == RES_MAIN_SCREEN && r.transferType == TRANSFER_TAKE && r.origOwner == 1) {
                    this.hasPendingUi = false;
                    this.pendingUiAutoRestore = false;
                    this.uiIntentVersion++;
                }
            } else if (r.transferType == TRANSFER_BORROW) {
                int holdIdx = (source >= 0 && source < HOLD_COUNT) ? source : SRC_OTHER;
                slot.hold[holdIdx] = true;
                slot.holdSnap[holdIdx] = r;
                slot.sawBorrow[holdIdx] = true;
                if (holdIdx == SRC_MU_CALL) {
                    slot.sawMuCallRelease = false;
                }
                slot.sawAnyBorrow = true;
                contributed = true;
                if (r.resourceId == RES_MAIN_SCREEN && this.hasPendingUi && this.pendingUiAutoRestore) {
                    this.hasPendingUi = false;
                    this.pendingUiAutoRestore = false;
                    this.uiIntentVersion++;
                }
            } else if (r.transferType == TRANSFER_UNBORROW) {
                if (r.resourceId == RES_MAIN_AUDIO && source == SRC_MU_CALL) {
                    slot.sawMuCallRelease = true;
                }
                if (r.resourceId == RES_MAIN_SCREEN && seq > 0L) {
                    this.evictedStartingScreenReleaseSeqFloor = appendBoundedSeq(
                        this.startingScreenReleaseSeqs, seq, this.evictedStartingScreenReleaseSeqFloor
                    );
                }
                if (source == SRC_RAW_RVC || source == SRC_HFP) {
                    /* Remember limited release even while another hold exists so it
                     * takes effect once the last attributed hold clears. */
                    slot.sawLimitedRelease = true;
                    slot.limitedReleaseSnap = r;
                    slot.limitedReleaseSource = source;
                    if (!slot.hasAttributedHold()) {
                        if (slot.holdInitialUnattributed && !slot.cnScreenInducedAudioBorrow) {
                            slot.holdInitialUnattributed = false;
                            slot.lastRelease = r;
                            slot.lastReleaseSource = source;
                            contributed = true;
                        } else if (!slot.hasInitial && !slot.sawAnyBorrow) {
                            slot.lastRelease = r;
                            slot.lastReleaseSource = source;
                            contributed = true;
                        }
                    }
                } else {
                    int holdIdx = (source >= 0 && source < HOLD_COUNT) ? source : SRC_OTHER;
                    slot.hold[holdIdx] = false;
                    slot.holdSnap[holdIdx] = null;
                    /* Do not let an unknown SRC_OTHER release or an unmatched audio release
                     * blindly clear an unattributed CN screen-induced baseline. */
                    boolean canClearUnattributed = !slot.sawBorrow[holdIdx]
                        && slot.holdInitialUnattributed
                        && !slot.cnScreenInducedAudioBorrow
                        && (source != SRC_OTHER || !this.stateSeeded);
                    if (canClearUnattributed) {
                        slot.holdInitialUnattributed = false;
                        slot.lastRelease = r;
                        slot.lastReleaseSource = source;
                        contributed = true;
                    } else if (!slot.hasAttributedHold() && slot.holdInitialUnattributed
                        && !slot.cnScreenInducedAudioBorrow && slot.sawLimitedRelease) {
                        slot.holdInitialUnattributed = false;
                        slot.lastRelease = slot.limitedReleaseSnap;
                        slot.lastReleaseSource = slot.limitedReleaseSource;
                        contributed = true;
                    } else {
                        slot.lastRelease = r;
                        slot.lastReleaseSource = source;
                        contributed = true;
                    }
                }
            } else {
                slot.hasPendingBase = true;
                slot.pendingBase = r;
                contributed = true;
            }
        }

        for (int i = 0; i < apps.length; i++) {
            AppSnap a = apps[i];
            if (a == null) continue;
            if (source == SRC_MU_CALL && a.appStateId == APP_PHONE_CALL) {
                this.hasExplicitMuCallPhone = true;
                this.explicitMuCallPhoneActive = a.state;
            } else if (a.appStateId == APP_PHONE_CALL
                && !a.state
                && this.hasExplicitMuCallPhone
                && this.explicitMuCallPhoneActive) {
                continue;
            }
            AppSlot slot = getOrCreateAppSlot(this.appSlots, a.appStateId);
            slot.hasPending = true;
            slot.pending = a;
            contributed = true;
        }

        if (contributed && reason != null) {
            this.lastReason = reason;
        }
    }

    private FilterResult filterFlushingModeLocked(FlushPlan fp, ModeBatch batch, LiveState live) {
        int source = classifyReason(batch.reason);
        boolean liveSeeded = live != null && live.seeded;
        ArrayList outRes = new ArrayList();
        ArrayList followRes = new ArrayList();
        ArrayList outApps = new ArrayList();

        for (int i = 0; i < batch.resources.length; i++) {
            ResourceSnap r = batch.resources[i];
            if (r == null) continue;
            ResourceSlot slot = getOrCreateResSlot(fp.slots, r.resourceId);
            if (r.transferType == TRANSFER_BORROW) {
                int holdIdx = (source >= 0 && source < HOLD_COUNT) ? source : SRC_OTHER;
                slot.hold[holdIdx] = true;
                slot.holdSnap[holdIdx] = r;
                slot.sawBorrow[holdIdx] = true;
                if (holdIdx == SRC_MU_CALL) {
                    slot.sawMuCallRelease = false;
                }
                slot.lastReleaseSource = -1;
                clearLiveParkReasonLocked(slot);
                outRes.add(r);
            } else if (r.transferType == TRANSFER_UNBORROW) {
                boolean hadHold = slot.hasAnyHold();
                if (r.resourceId == RES_MAIN_AUDIO && source == SRC_MU_CALL) {
                    slot.sawMuCallRelease = true;
                }
                if (source == SRC_RAW_RVC || source == SRC_HFP) {
                    slot.sawLimitedRelease = true;
                    slot.limitedReleaseSnap = r;
                    slot.limitedReleaseSource = source;
                    if (!slot.hasAttributedHold() && slot.holdInitialUnattributed
                        && !slot.cnScreenInducedAudioBorrow) {
                        slot.holdInitialUnattributed = false;
                    }
                } else {
                    int holdIdx = (source >= 0 && source < HOLD_COUNT) ? source : SRC_OTHER;
                    slot.hold[holdIdx] = false;
                    slot.holdSnap[holdIdx] = null;
                    if (!slot.sawBorrow[holdIdx] && slot.holdInitialUnattributed
                        && !slot.cnScreenInducedAudioBorrow
                        && (source != SRC_OTHER || !fp.stateSeeded)) {
                        slot.holdInitialUnattributed = false;
                    } else if (!slot.hasAttributedHold() && slot.holdInitialUnattributed
                        && !slot.cnScreenInducedAudioBorrow && slot.sawLimitedRelease) {
                        slot.holdInitialUnattributed = false;
                    }
                }
                reconcileSeededMuCallAudioConstraintLocked(slot, liveSeeded, live);
                if (r.resourceId == RES_MAIN_AUDIO
                    && slot.cnScreenInducedAudioBorrow
                    && slot.holdInitialUnattributed
                    && !slot.hasAttributedHold()
                    && !isScreenConstraintHeldLocked(fp.slots)
                    && !(liveSeeded && live.screenRestricted)
                    && !hasQueuedBorrowLocked(RES_MAIN_SCREEN)
                    && !hasQueuedBorrowLocked(RES_MAIN_AUDIO)
                    && !isReleaseVetoed(RES_MAIN_AUDIO, source, liveSeeded, live)) {
                    slot.holdInitialUnattributed = false;
                    slot.cnReconciledPending = true;
                }
                if (slot.hasAnyHold() || isReleaseVetoed(r.resourceId, source, liveSeeded, live)) {
                    Log.w(TAG, "filter flushing UNBORROW gen=" + fp.generation
                        + " resId=" + r.resourceId + " src=" + source);
                } else {
                    outRes.add(r);
                    if (slot.deferredExposingBase != null
                        && (hadHold || matchesLiveParkReleaseSource(slot, source))) {
                        followRes.add(slot.deferredExposingBase);
                        slot.deferredExposingBase = null;
                        clearLiveParkReasonLocked(slot);
                    }
                    if (r.resourceId == RES_MAIN_SCREEN
                        && !isScreenConstraintHeldLocked(fp.slots)
                        && !(liveSeeded && (live.screenRestricted || live.audioRestricted || live.audioPausedOrMuted))
                        && !hasQueuedBorrowLocked(RES_MAIN_SCREEN)
                        && !hasQueuedBorrowLocked(RES_MAIN_AUDIO)) {
                        ResourceSlot audioSlot = findResSlot(fp.slots, RES_MAIN_AUDIO);
                        if (audioSlot != null
                            && audioSlot.deferredExposingBase != null
                            && audioSlot.cnScreenInducedAudioBorrow
                            && audioSlot.holdInitialUnattributed
                            && !audioSlot.hasAttributedHold()) {
                            audioSlot.holdInitialUnattributed = false;
                            audioSlot.cnReconciledPending = true;
                            followRes.add(audioSlot.deferredExposingBase);
                            audioSlot.deferredExposingBase = null;
                            clearLiveParkReasonLocked(audioSlot);
                        }
                    }
                }
            } else if (r.transferType == TRANSFER_UNTAKE) {
                reconcileSeededMuCallAudioConstraintLocked(slot, liveSeeded, live);
                if (r.resourceId == RES_MAIN_AUDIO
                    && slot.cnScreenInducedAudioBorrow
                    && slot.holdInitialUnattributed
                    && !slot.hasAttributedHold()
                    && !isScreenConstraintHeldLocked(fp.slots)
                    && !(liveSeeded && (live.screenRestricted || live.audioRestricted || live.audioPausedOrMuted))
                    && !hasQueuedBorrowLocked(RES_MAIN_SCREEN)
                    && !hasQueuedBorrowLocked(RES_MAIN_AUDIO)) {
                    slot.holdInitialUnattributed = false;
                    slot.cnReconciledPending = true;
                }
                if (slot.hasAnyHold() || isResourceLiveBlocked(r.resourceId, live, -1)
                    || hasQueuedBorrowLocked(r.resourceId)) {
                    slot.deferredExposingBase = r;
                    if (!slot.hasAnyHold() && !hasQueuedBorrowLocked(r.resourceId)) {
                        recordLiveParkReasonLocked(slot, live);
                    } else {
                        clearLiveParkReasonLocked(slot);
                    }
                    Log.i(TAG, "defer exposing UNTAKE while held gen=" + fp.generation
                        + " resId=" + r.resourceId);
                } else {
                    slot.deferredExposingBase = null;
                    clearLiveParkReasonLocked(slot);
                    outRes.add(r);
                }
            } else {
                slot.deferredExposingBase = null;
                clearLiveParkReasonLocked(slot);
                outRes.add(r);
            }
        }

        for (int i = 0; i < batch.appStates.length; i++) {
            AppSnap a = batch.appStates[i];
            if (a == null) continue;
            if (source == SRC_MU_CALL && a.appStateId == APP_PHONE_CALL) {
                fp.hasExplicitMuCallPhone = true;
                fp.explicitMuCallPhoneActive = a.state;
                outApps.add(a);
            } else if (a.appStateId == APP_PHONE_CALL
                && !a.state
                && fp.hasExplicitMuCallPhone
                && fp.explicitMuCallPhoneActive) {
                continue;
            } else {
                outApps.add(a);
            }
        }

        ModeBatch primary = (outRes.isEmpty() && outApps.isEmpty())
            ? null
            : new ModeBatch(toSnapArray(outRes), toAppArray(outApps), batch.reason);
        ModeBatch followUp = followRes.isEmpty()
            ? null
            : new ModeBatch(toSnapArray(followRes), EMPTY_APP, "deferred:base-after-release");
        return new FilterResult(primary, followUp);
    }

    private void applyUiCancellationFromModeLocked(ResourceSnap[] res) {
        if (this.pendingFlush == null) return;
        for (int i = 0; i < res.length; i++) {
            ResourceSnap r = res[i];
            if (r == null || r.resourceId != RES_MAIN_SCREEN) continue;
            if ((r.transferType == TRANSFER_TAKE && r.origOwner == 1)
                || r.transferType == TRANSFER_BORROW) {
                this.pendingFlush.uiCancelled = true;
                this.uiIntentVersion++;
                this.dropQueuedUiLocked();
                return;
            }
        }
    }

    private void buildFlushBatchesLocked(FlushPlan fp, LiveState live) {
        ArrayList firstRes = new ArrayList();
        ArrayList secondRes = new ArrayList();
        boolean liveSeeded = live != null && live.seeded;

        for (int i = 0; i < fp.slots.size(); i++) {
            ResourceSlot slot = (ResourceSlot)fp.slots.get(i);
            ResourceSnap base = slot.hasPendingBase ? slot.pendingBase : null;
            reconcileSeededMuCallAudioConstraintLocked(slot, liveSeeded, live);
            boolean stillHeld = slot.hasAnyHold();

            int baseRelSrc = (slot.lastReleaseSource >= 0) ? slot.lastReleaseSource : -1;
            if (stillHeld
                && slot.resourceId == RES_MAIN_AUDIO
                && slot.cnScreenInducedAudioBorrow
                && slot.holdInitialUnattributed
                && !slot.hasAttributedHold()
                && base != null
                && base.transferType == TRANSFER_UNTAKE
                && !isScreenConstraintHeldLocked(fp.slots)
                && !(liveSeeded && live.screenRestricted)
                && !isResourceLiveBlocked(RES_MAIN_AUDIO, live, baseRelSrc)
                && !hasQueuedBorrowLocked(RES_MAIN_SCREEN)
                && !hasQueuedBorrowLocked(RES_MAIN_AUDIO)) {
                /* Reconcile CN's screen-induced initial AUDIO BORROW once the screen
                 * restriction clears and an explicit DEVICE audio UNTAKE exists,
                 * without touching independent audio pause/phone/eCall holds. Keep
                 * cnScreenInducedAudioBorrow set until dispatch succeeds so a renewed
                 * screen restriction before send re-parks the UNTAKE. */
                slot.holdInitialUnattributed = false;
                slot.cnReconciledPending = true;
                stillHeld = false;
            }

            if (stillHeld) {
                /* Do not permanently cancel pending explicit UI here; planForUi and
                 * executeQueuedSend re-check hasSurvivingScreenHoldLocked() at dispatch
                 * (note planForUi marks uiSent=true when it runs, so an explicit tap is
                 * dropped if the hold still survives at that point; stock re-issues the
                 * paired UI(0) when the hold later releases with owner DEVICE). */
                if (slot.resourceId == RES_MAIN_SCREEN) {
                    this.markFailedFlushPlanReleasesLocked(fp);
                }
                ResourceSnap borrow = slot.selectSurvivingBorrow();
                if (base != null && base.transferType == TRANSFER_UNTAKE) {
                    /* Never emit an exposing UNTAKE before BORROW while held; keep
                     * UNTAKE deferred until the blocking hold clears during FLUSHING. */
                    slot.deferredExposingBase = base;
                    clearLiveParkReasonLocked(slot);
                    if (borrow != null && (!slot.baselineBorrowed || !borrow.sameWire(slot.initial))) {
                        firstRes.add(borrow);
                    }
                } else if (base != null) {
                    firstRes.add(base);
                    if (borrow != null) {
                        secondRes.add(borrow);
                    }
                } else if (borrow != null) {
                    if (!slot.baselineBorrowed || !borrow.sameWire(slot.initial)) {
                        firstRes.add(borrow);
                    }
                }
            } else {
                ResourceSnap release = null;
                boolean vetoed = false;
                if (slot.baselineBorrowed && slot.lastRelease != null) {
                    vetoed = isReleaseVetoed(slot.resourceId, slot.lastReleaseSource, liveSeeded, live);
                    if (vetoed) {
                        Log.w(TAG, "veto release gen=" + fp.generation
                            + " resId=" + slot.resourceId
                            + " src=" + slot.lastReleaseSource);
                        if (slot.resourceId == RES_MAIN_SCREEN) {
                            fp.uiCancelled = true;
                            this.markFailedFlushPlanReleasesLocked(fp);
                        }
                    } else {
                        release = slot.lastRelease;
                    }
                } else if (!slot.hasInitial && !slot.sawAnyBorrow && slot.lastRelease != null) {
                    vetoed = isReleaseVetoed(slot.resourceId, slot.lastReleaseSource, liveSeeded, live);
                    if (!vetoed) {
                        Log.w(TAG, "preserving lone UNBORROW on unknown baseline gen="
                            + fp.generation + " resId=" + slot.resourceId);
                        release = slot.lastRelease;
                    } else if (slot.resourceId == RES_MAIN_SCREEN) {
                        fp.uiCancelled = true;
                        this.markFailedFlushPlanReleasesLocked(fp);
                    }
                }
                if (base != null && base.transferType == TRANSFER_UNTAKE
                    && (vetoed || isResourceLiveBlocked(slot.resourceId, live, baseRelSrc)
                        || hasQueuedBorrowLocked(slot.resourceId))) {
                    slot.deferredExposingBase = base;
                    if (!slot.hasAnyHold() && !hasQueuedBorrowLocked(slot.resourceId)) {
                        recordLiveParkReasonLocked(slot, live);
                    } else {
                        clearLiveParkReasonLocked(slot);
                    }
                    base = null;
                }
                if (release != null && base != null) {
                    firstRes.add(release);
                    secondRes.add(base);
                } else if (release != null) {
                    firstRes.add(release);
                } else if (base != null) {
                    firstRes.add(base);
                }
            }
        }

        ArrayList outApps = new ArrayList();
        for (int i = 0; i < fp.apps.size(); i++) {
            AppSlot slot = (AppSlot)fp.apps.get(i);
            if (!slot.hasPending || slot.pending == null) continue;
            if (slot.hasInitial && slot.pending.sameWire(slot.initial)) continue;
            outApps.add(slot.pending);
        }

        String reason = fp.lastReason != null ? ("deferred:" + fp.lastReason) : "deferred";
        ResourceSnap[] r1 = toSnapArray(firstRes);
        ResourceSnap[] r2 = toSnapArray(secondRes);
        AppSnap[] a1 = toAppArray(outApps);

        if (r1.length > 0 || a1.length > 0) {
            fp.firstBatch = new ModeBatch(r1, a1, reason);
        }
        if (r2.length > 0) {
            fp.secondBatch = new ModeBatch(r2, EMPTY_APP, reason);
        }
        Log.i(TAG, "flush plan gen=" + fp.generation
            + " b1=" + formatResSnaps(r1) + " apps=" + a1.length
            + " b2=" + formatResSnaps(r2)
            + " ui=" + (fp.hasUi && !fp.uiCancelled));
    }

    private static boolean isReleaseVetoed(int resourceId, int releaseSource, boolean liveSeeded, LiveState live) {
        if (!liveSeeded || live == null) return false;
        if (resourceId == RES_MAIN_SCREEN) {
            return live.screenRestricted;
        }
        if (resourceId == RES_MAIN_AUDIO) {
            if (live.audioRestricted) return true;
            if (live.audioPausedOrMuted && releaseSource != SRC_AUDIO_PAUSE) return true;
        }
        return false;
    }

    private void resetLocked() {
        this.generation++;
        this.state = STATE_IDLE;
        this.pendingFlush = null;
        this.sessionDeviceKey = null;
        this.activeStartSeq = 0L;
        this.activeDeferredBases = null;
        this.activeDeferredDeviceKey = null;
        this.recheckDeferredBasesPending = false;
        this.failedReleaseSeqs.clear();
        this.evictedFailedReleaseSeqFloor = 0L;
        this.uiIntentVersion++;
        this.cancelUiRevision++;
        this.clearStartingLocked();
    }

    private void clearStartingLocked() {
        this.startReturned = false;
        this.activationSeen = false;
        this.rejectedActivation = false;
        this.pendingActivationDeviceKey = null;
        this.alreadyActiveRebind = false;
        this.stateSeeded = false;
        this.resSlots = new ArrayList();
        this.appSlots = new ArrayList();
        this.startingScreenReleaseSeqs = new ArrayList();
        this.evictedStartingScreenReleaseSeqFloor = 0L;
        this.hasExplicitMuCallPhone = false;
        this.explicitMuCallPhoneActive = false;
        this.lastReason = null;
        this.hasPendingUi = false;
        this.pendingUiAutoRestore = false;
        this.pendingUiCapturedUrlSeq = 0L;
    }

    private void absorbLeadingQueuedSendsIntoStartingLocked() {
        while (!this.queue.isEmpty()) {
            Object head = this.queue.get(0);
            if (head instanceof Baton) return;
            this.queue.remove(0);
            this.absorbOneQueuedSendLocked((QueuedSend)head);
        }
    }

    private void absorbOneQueuedSendLocked(QueuedSend qs) {
        if (qs.seq <= this.latestResetSeq || qs.seq <= this.activeStartSeq) return;
        if (qs.bindingEpoch != this.sessionBindingEpoch) return;
        if (qs.checkGeneration && qs.generation != this.generation) return;
        if (qs.isUi) {
            if (qs.uiAutoRestore && qs.generation != this.generation) {
                return;
            }
            if (qs.uiAutoRestore && qs.expectedCancelUiRev >= 0L
                && qs.expectedCancelUiRev != this.cancelUiRevision) {
                return;
            }
            if (!this.hasPendingUi || this.pendingUiAutoRestore || !qs.uiAutoRestore) {
                this.hasPendingUi = true;
                this.pendingUiAutoRestore = qs.uiAutoRestore;
                this.pendingUiCapturedUrlSeq = qs.capturedUrlSeq;
                this.uiIntentVersion++;
            }
        } else if (qs.batch != null) {
            this.mergeLocked(
                qs.batch.resources,
                qs.batch.appStates,
                qs.batch.reason,
                classifyReason(qs.batch.reason),
                qs.seq
            );
        }
    }

    private void invalidateFailedBindEpochLocked(long failedEpoch) {
        for (int i = this.queue.size() - 1; i >= 0; i--) {
            Object item = this.queue.get(i);
            if (item instanceof QueuedSend && ((QueuedSend)item).bindingEpoch <= failedEpoch) {
                this.queue.remove(i);
            }
        }
        if (this.pendingStartSeq != 0L && this.pendingStartEpoch <= failedEpoch) {
            this.pendingStartSeq = 0L;
            this.pendingStartGen = 0L;
            this.pendingStartEpoch = 0L;
        }
        if (this.pendingBindingEpoch == failedEpoch) {
            this.latestResetSeq = ++this.nextSeq;
        }
    }

    private void dropAllQueuedSendsLocked() {
        for (int i = this.queue.size() - 1; i >= 0; i--) {
            if (this.queue.get(i) instanceof QueuedSend) {
                this.queue.remove(i);
            }
        }
    }

    private void dropStaleEpochQueuedSendsLocked() {
        for (int i = this.queue.size() - 1; i >= 0; i--) {
            Object item = this.queue.get(i);
            if (item instanceof QueuedSend && ((QueuedSend)item).bindingEpoch < this.installedBindingEpoch) {
                this.queue.remove(i);
            }
        }
    }

    private void dropGenerationQueuedSendsLocked() {
        for (int i = this.queue.size() - 1; i >= 0; i--) {
            Object item = this.queue.get(i);
            if (item instanceof QueuedSend && ((QueuedSend)item).checkGeneration) {
                this.queue.remove(i);
            }
        }
    }

    private void transitionFlushingToActiveLocked() {
        ArrayList carried = null;
        if (this.pendingFlush != null) {
            FlushPlan fp = this.pendingFlush;
            for (int i = 0; i < fp.slots.size(); i++) {
                ResourceSlot s = (ResourceSlot)fp.slots.get(i);
                if (s.deferredExposingBase != null) {
                    if (carried == null) carried = new ArrayList();
                    carried.add(new DeferredBase(s, fp.stateSeeded));
                }
            }
            if (carried != null) {
                this.activeDeferredBases = carried;
                this.activeDeferredGen = fp.generation;
                this.activeDeferredEpoch = fp.bindingEpoch;
                this.activeDeferredDeviceKey = fp.deviceKey;
                this.recheckDeferredBasesPending = this.hasRecheckableDeferredBaseLocked();
                Log.i(TAG, "carry " + carried.size() + " deferred UNTAKE(s) into ACTIVE gen=" + fp.generation);
            } else {
                this.activeDeferredBases = null;
                this.activeDeferredDeviceKey = null;
                this.recheckDeferredBasesPending = false;
            }
        }
        this.pendingFlush = null;
        this.sessionDeviceKey = null;
        this.state = STATE_ACTIVE;
    }

    private void applyActiveDeferredBasesAfterSend(QueuedSend qs) {
        ArrayList candidates = null;
        long expectedGen;
        long expectedEpoch;
        Object devKey;
        synchronized (this.lock) {
            if (this.state != STATE_ACTIVE
                || this.activeDeferredBases == null
                || qs.bindingEpoch != this.installedBindingEpoch
                || this.activeDeferredEpoch != this.installedBindingEpoch) {
                return;
            }
            int source = classifyReason(qs.batch.reason);
            expectedGen = this.activeDeferredGen;
            expectedEpoch = this.activeDeferredEpoch;
            devKey = this.activeDeferredDeviceKey;
            for (int i = 0; i < qs.batch.resources.length; i++) {
                ResourceSnap r = qs.batch.resources[i];
                if (r == null) continue;
                int idx = findDeferredBaseIndexLocked(r.resourceId);
                if (idx >= 0) {
                    DeferredBase db = (DeferredBase)this.activeDeferredBases.get(idx);
                    if (r.transferType == TRANSFER_TAKE || r.transferType == TRANSFER_UNTAKE) {
                        /* Superseded by newer permanent intent. */
                        this.activeDeferredBases.remove(idx);
                    } else if (r.transferType == TRANSFER_BORROW) {
                        int holdIdx = (source >= 0 && source < HOLD_COUNT) ? source : SRC_OTHER;
                        db.hold[holdIdx] = true;
                        db.sawBorrow[holdIdx] = true;
                        if (holdIdx == SRC_MU_CALL) {
                            db.sawMuCallRelease = false;
                        }
                        db.hadLiveBlockAfterRelease = false;
                        db.parkedByLiveScreenRestriction = false;
                        db.parkedByLiveAudioRestriction = false;
                        db.parkedByLiveAudioPause = false;
                        db.cnCrossResourceCandidate = false;
                    } else if (r.transferType == TRANSFER_UNBORROW) {
                        boolean hadHold = db.hasAnyHold();
                        if (r.resourceId == RES_MAIN_AUDIO && source == SRC_MU_CALL) {
                            db.sawMuCallRelease = true;
                        }
                        if (source == SRC_RAW_RVC || source == SRC_HFP) {
                            db.sawLimitedRelease = true;
                            if (!db.hasAttributedHold() && db.holdInitialUnattributed
                                && !db.cnScreenInducedAudioBorrow) {
                                db.holdInitialUnattributed = false;
                            }
                        } else {
                            int holdIdx = (source >= 0 && source < HOLD_COUNT) ? source : SRC_OTHER;
                            db.hold[holdIdx] = false;
                            if (!db.sawBorrow[holdIdx] && db.holdInitialUnattributed
                                && !db.cnScreenInducedAudioBorrow
                                && (source != SRC_OTHER || !db.stateSeeded)) {
                                db.holdInitialUnattributed = false;
                            } else if (!db.hasAttributedHold() && db.holdInitialUnattributed
                                && !db.cnScreenInducedAudioBorrow && db.sawLimitedRelease) {
                                db.holdInitialUnattributed = false;
                            }
                        }
                        if (!db.hasAnyHold()) {
                            boolean matched;
                            if (hadHold) {
                                matched = true;
                            } else {
                                matched = matchesLiveParkReleaseSource(db, source);
                            }
                            if (matched) {
                                db.triggerReleaseSource = source;
                                db.cnCrossResourceCandidate = false;
                                if (candidates == null) candidates = new ArrayList();
                                if (!candidates.contains(db)) candidates.add(db);
                            }
                        } else if (r.resourceId == RES_MAIN_AUDIO
                            && db.hold[SRC_CONSTRAINT]
                            && !db.sawBorrow[SRC_CONSTRAINT]
                            && db.sawMuCallRelease) {
                            /* Seeded AUDIO_MEDIA constraint may have come from a pre-existing
                             * MU/OnlinePOI call; re-evaluate once live state clears. */
                            db.triggerReleaseSource = source;
                            db.cnCrossResourceCandidate = db.cnScreenInducedAudioBorrow;
                            if (candidates == null) candidates = new ArrayList();
                            if (!candidates.contains(db)) candidates.add(db);
                        } else if (r.resourceId == RES_MAIN_AUDIO
                            && db.cnScreenInducedAudioBorrow
                            && db.holdInitialUnattributed
                            && !db.hasAttributedHold()) {
                            /* Last attributed audio blocker cleared on a CN screen-induced
                             * borrow; re-evaluate reconciliation against live screen state. */
                            db.triggerReleaseSource = source;
                            db.cnCrossResourceCandidate = true;
                            if (candidates == null) candidates = new ArrayList();
                            if (!candidates.contains(db)) candidates.add(db);
                        }
                    }
                }
                /* CN cross-resource reconciliation: when a SCREEN restriction releases in ACTIVE,
                 * evaluate any deferred AUDIO UNTAKE parked behind the screen-induced CN borrow. */
                if (r.resourceId == RES_MAIN_SCREEN
                    && r.transferType == TRANSFER_UNBORROW
                    && (source == SRC_CONSTRAINT || source == SRC_RAW_RVC)) {
                    int audioIdx = findDeferredBaseIndexLocked(RES_MAIN_AUDIO);
                    if (audioIdx >= 0) {
                        DeferredBase adb = (DeferredBase)this.activeDeferredBases.get(audioIdx);
                        if (adb.cnScreenInducedAudioBorrow
                            && adb.holdInitialUnattributed
                            && !adb.hasAttributedHold()) {
                            adb.triggerReleaseSource = source;
                            adb.cnCrossResourceCandidate = true;
                            if (candidates == null) candidates = new ArrayList();
                            if (!candidates.contains(adb)) candidates.add(adb);
                        }
                    }
                }
            }
            if (this.activeDeferredBases.isEmpty()) {
                this.activeDeferredBases = null;
                this.activeDeferredDeviceKey = null;
            }
        }
        if (candidates == null || candidates.isEmpty()) return;

        ArrayList toEmit = new ArrayList();
        for (int attempt = 0; attempt < 8; attempt++) {
            long sRev;
            long aRev;
            long oRev;
            long liveSeqBefore;
            boolean watchS = false;
            boolean watchA = false;
            boolean watchO = false;
            synchronized (this.lock) {
                if (this.state != STATE_ACTIVE
                    || this.activeDeferredBases == null
                    || this.activeDeferredGen != expectedGen
                    || this.activeDeferredEpoch != expectedEpoch
                    || this.installedBindingEpoch != expectedEpoch) {
                    return;
                }
                for (int i = 0; i < candidates.size(); i++) {
                    DeferredBase db = (DeferredBase)candidates.get(i);
                    if (db.resourceId == RES_MAIN_SCREEN) watchS = true;
                    else if (db.resourceId == RES_MAIN_AUDIO) {
                        watchA = true;
                        if (db.cnScreenInducedAudioBorrow) watchS = true;
                    } else watchO = true;
                }
                sRev = this.screenHoldRevision;
                aRev = this.audioHoldRevision;
                oRev = this.otherHoldRevision;
                liveSeqBefore = this.liveStateUpdateSeq;
            }
            boolean valid = safeIsActivationValid(devKey);
            LiveState live = valid ? safeProbeLiveState() : null;
            synchronized (this.lock) {
                if (this.state != STATE_ACTIVE
                    || this.activeDeferredBases == null
                    || this.activeDeferredGen != expectedGen
                    || this.activeDeferredEpoch != expectedEpoch
                    || this.installedBindingEpoch != expectedEpoch) {
                    return;
                }
                if (!valid) {
                    this.activeDeferredBases = null;
                    this.activeDeferredDeviceKey = null;
                    this.recheckDeferredBasesPending = false;
                    return;
                }
                if (hasHoldRevChangedLocked(sRev, aRev, oRev, watchS, watchA, watchO)
                    || this.liveStateUpdateSeq != liveSeqBefore) {
                    if (attempt < 7) {
                        continue;
                    }
                    /* Bounded retry exhausted under churn: stay parked and recheck on next update. */
                    for (int i = 0; i < candidates.size(); i++) {
                        DeferredBase db = (DeferredBase)candidates.get(i);
                        if (this.activeDeferredBases.indexOf(db) >= 0) {
                            db.hadLiveBlockAfterRelease = true;
                            this.recheckDeferredBasesPending = true;
                        }
                    }
                    break;
                }
                boolean liveSeeded = (live != null && live.seeded);
                for (int i = 0; i < candidates.size(); i++) {
                    DeferredBase db = (DeferredBase)candidates.get(i);
                    int idx = this.activeDeferredBases.indexOf(db);
                    if (idx < 0) continue;
                    if (liveSeeded) {
                        db.requireSeededLive = true;
                    }
                    boolean probeUsable = liveSeeded || !db.requireSeededLive;
                    if (probeUsable) {
                        reconcileSeededMuCallAudioConstraintLocked(db, liveSeeded, live);
                    }
                    boolean cnCandidate = db.cnCrossResourceCandidate
                        || (db.resourceId == RES_MAIN_AUDIO && db.cnScreenInducedAudioBorrow
                            && db.holdInitialUnattributed && !db.hasAttributedHold());
                    db.cnCrossResourceCandidate = false;
                    if (cnCandidate) {
                        int audioRelSrc = (db.triggerReleaseSource == SRC_AUDIO_PAUSE) ? SRC_AUDIO_PAUSE : -1;
                        boolean screenBlocked = !probeUsable
                            || (liveSeeded && live.screenRestricted)
                            || hasQueuedBorrowLocked(RES_MAIN_SCREEN)
                            || isActiveScreenConstraintHeldLocked();
                        boolean audioLiveBlocked = !probeUsable
                            || isResourceLiveBlocked(RES_MAIN_AUDIO, live, audioRelSrc);
                        if (db.cnScreenInducedAudioBorrow
                            && db.holdInitialUnattributed
                            && !db.hasAttributedHold()
                            && !screenBlocked
                            && !audioLiveBlocked
                            && !hasQueuedBorrowLocked(RES_MAIN_AUDIO)) {
                            db.holdInitialUnattributed = false;
                            db.cnScreenInducedAudioBorrow = false;
                            db.hadLiveBlockAfterRelease = false;
                            this.activeDeferredBases.remove(idx);
                            toEmit.add(db.base);
                        } else if (!hasQueuedBorrowLocked(RES_MAIN_AUDIO)
                            && (!db.hasAttributedHold()
                                || (db.hold[SRC_CONSTRAINT] && !db.sawBorrow[SRC_CONSTRAINT] && db.sawMuCallRelease))
                            && (!probeUsable || audioLiveBlocked
                                || (db.sawMuCallRelease && liveSeeded && live.audioRestricted))) {
                            db.hadLiveBlockAfterRelease = true;
                            if (liveSeeded) {
                                recordLiveParkReasonLocked(db, live);
                            }
                        }
                        continue;
                    }
                    if (probeUsable
                        && !db.hasAnyHold()
                        && !isResourceLiveBlocked(db.resourceId, live, db.triggerReleaseSource)
                        && !hasQueuedBorrowLocked(db.resourceId)) {
                        db.hadLiveBlockAfterRelease = false;
                        this.activeDeferredBases.remove(idx);
                        toEmit.add(db.base);
                    } else if (!hasQueuedBorrowLocked(db.resourceId)
                        && (!db.hasAnyHold()
                            || (db.resourceId == RES_MAIN_AUDIO && db.hold[SRC_CONSTRAINT]
                                && !db.sawBorrow[SRC_CONSTRAINT] && db.sawMuCallRelease))) {
                        db.hadLiveBlockAfterRelease = true;
                        if (liveSeeded) {
                            recordLiveParkReasonLocked(db, live);
                        }
                    }
                }
                if (this.activeDeferredBases.isEmpty()) {
                    this.activeDeferredBases = null;
                    this.activeDeferredDeviceKey = null;
                    this.recheckDeferredBasesPending = false;
                }
                break;
            }
        }
        if (!toEmit.isEmpty()) {
            ModeBatch batch = new ModeBatch(toSnapArray(toEmit), EMPTY_APP, "deferred:base-after-release");
            Log.i(TAG, "emit deferred UNTAKE after ACTIVE release: " + formatResSnaps(batch.resources));
            try {
                this.sink.sendModeChange(batch, true);
            } catch (Throwable t) {
                Log.w(TAG, "deferred UNTAKE after ACTIVE release failed", t);
            }
        }
    }

    private boolean hasRecheckableDeferredBaseLocked() {
        if (this.activeDeferredBases == null) return false;
        for (int i = 0; i < this.activeDeferredBases.size(); i++) {
            DeferredBase db = (DeferredBase)this.activeDeferredBases.get(i);
            if (db.hadLiveBlockAfterRelease) return true;
        }
        return false;
    }

    private void recheckActiveDeferredBasesAsWriter() {
        ArrayList toEmit = new ArrayList();
        for (int attempt = 0; attempt < 8; attempt++) {
            long expectedGen;
            long expectedEpoch;
            Object devKey;
            long sRev;
            long aRev;
            long oRev;
            long liveSeqBefore;
            boolean watchS = false;
            boolean watchA = false;
            boolean watchO = false;
            synchronized (this.lock) {
                if (this.state != STATE_ACTIVE
                    || this.activeDeferredBases == null
                    || this.activeDeferredEpoch != this.installedBindingEpoch
                    || !this.hasRecheckableDeferredBaseLocked()) {
                    return;
                }
                expectedGen = this.activeDeferredGen;
                expectedEpoch = this.activeDeferredEpoch;
                devKey = this.activeDeferredDeviceKey;
                for (int i = 0; i < this.activeDeferredBases.size(); i++) {
                    DeferredBase db = (DeferredBase)this.activeDeferredBases.get(i);
                    if (!db.hadLiveBlockAfterRelease) continue;
                    if (db.resourceId == RES_MAIN_SCREEN) watchS = true;
                    else if (db.resourceId == RES_MAIN_AUDIO) {
                        watchA = true;
                        if (db.cnScreenInducedAudioBorrow) watchS = true;
                    } else watchO = true;
                }
                sRev = this.screenHoldRevision;
                aRev = this.audioHoldRevision;
                oRev = this.otherHoldRevision;
                liveSeqBefore = this.liveStateUpdateSeq;
            }
            boolean valid = safeIsActivationValid(devKey);
            LiveState live = valid ? safeProbeLiveState() : null;
            boolean liveSeeded = (live != null && live.seeded);
            synchronized (this.lock) {
                if (this.state != STATE_ACTIVE
                    || this.activeDeferredBases == null
                    || this.activeDeferredGen != expectedGen
                    || this.activeDeferredEpoch != expectedEpoch
                    || this.installedBindingEpoch != expectedEpoch) {
                    return;
                }
                if (!valid) {
                    this.activeDeferredBases = null;
                    this.activeDeferredDeviceKey = null;
                    this.recheckDeferredBasesPending = false;
                    return;
                }
                if (hasHoldRevChangedLocked(sRev, aRev, oRev, watchS, watchA, watchO)
                    || this.liveStateUpdateSeq != liveSeqBefore) {
                    if (attempt < 7) {
                        continue;
                    }
                    break;
                }
                for (int i = this.activeDeferredBases.size() - 1; i >= 0; i--) {
                    DeferredBase db = (DeferredBase)this.activeDeferredBases.get(i);
                    if (!db.hadLiveBlockAfterRelease) continue;
                    if (liveSeeded) {
                        db.requireSeededLive = true;
                    }
                    /* Require a seeded probe once a live handler has ever been observed. */
                    if (db.requireSeededLive && !liveSeeded) continue;
                    reconcileSeededMuCallAudioConstraintLocked(db, liveSeeded, live);
                    if (db.resourceId == RES_MAIN_AUDIO
                        && db.cnScreenInducedAudioBorrow
                        && db.holdInitialUnattributed
                        && !db.hasAttributedHold()) {
                        boolean screenBlocked = (liveSeeded && live.screenRestricted)
                            || hasQueuedBorrowLocked(RES_MAIN_SCREEN)
                            || isActiveScreenConstraintHeldLocked();
                        if (!screenBlocked
                            && !isResourceLiveBlocked(RES_MAIN_AUDIO, live, -1)
                            && !hasQueuedBorrowLocked(RES_MAIN_AUDIO)) {
                            db.holdInitialUnattributed = false;
                            db.cnScreenInducedAudioBorrow = false;
                            db.hadLiveBlockAfterRelease = false;
                            this.activeDeferredBases.remove(i);
                            toEmit.add(db.base);
                        }
                    } else if (!db.hasAnyHold()
                        && !isResourceLiveBlocked(db.resourceId, live, -1)
                        && !hasQueuedBorrowLocked(db.resourceId)) {
                        db.hadLiveBlockAfterRelease = false;
                        this.activeDeferredBases.remove(i);
                        toEmit.add(db.base);
                    }
                }
                if (this.activeDeferredBases.isEmpty()) {
                    this.activeDeferredBases = null;
                    this.activeDeferredDeviceKey = null;
                    this.recheckDeferredBasesPending = false;
                }
                break;
            }
        }
        if (!toEmit.isEmpty()) {
            ModeBatch batch = new ModeBatch(toSnapArray(toEmit), EMPTY_APP, "deferred:base-after-state-update");
            Log.i(TAG, "emit deferred UNTAKE after live state update: " + formatResSnaps(batch.resources));
            try {
                this.sink.sendModeChange(batch, true);
            } catch (Throwable t) {
                Log.w(TAG, "deferred UNTAKE after live state update failed", t);
            }
        }
    }

    private static void reconcileSeededMuCallAudioConstraintLocked(
        ResourceSlot slot,
        boolean liveSeeded,
        LiveState live
    ) {
        if (slot.resourceId == RES_MAIN_AUDIO
            && slot.hold[SRC_CONSTRAINT]
            && !slot.sawBorrow[SRC_CONSTRAINT]
            && slot.sawMuCallRelease
            && liveSeeded
            && !live.audioRestricted) {
            slot.hold[SRC_CONSTRAINT] = false;
            slot.holdSnap[SRC_CONSTRAINT] = null;
            if (slot.cnScreenInducedAudioBorrow) {
                slot.holdInitialUnattributed = true;
            }
        }
    }

    private static void reconcileSeededMuCallAudioConstraintLocked(
        DeferredBase db,
        boolean liveSeeded,
        LiveState live
    ) {
        if (db.resourceId == RES_MAIN_AUDIO
            && db.hold[SRC_CONSTRAINT]
            && !db.sawBorrow[SRC_CONSTRAINT]
            && db.sawMuCallRelease
            && liveSeeded
            && !live.audioRestricted) {
            db.hold[SRC_CONSTRAINT] = false;
            if (db.cnScreenInducedAudioBorrow) {
                db.holdInitialUnattributed = true;
            }
        }
    }

    private int findDeferredBaseIndexLocked(int resourceId) {
        if (this.activeDeferredBases == null) return -1;
        for (int i = 0; i < this.activeDeferredBases.size(); i++) {
            if (((DeferredBase)this.activeDeferredBases.get(i)).resourceId == resourceId) return i;
        }
        return -1;
    }

    private ModeBatch revalidatePlannedBatchLocked(
        FlushPlan fp,
        ModeBatch batch,
        LiveState live,
        boolean fromFlushPlan,
        long queuedSeq,
        int releaseSource
    ) {
        if (batch == null) return null;
        boolean liveSeeded = live != null && live.seeded;
        ArrayList kept = null;
        for (int i = 0; i < batch.resources.length; i++) {
            ResourceSnap r = batch.resources[i];
            boolean drop = false;
            if (r != null && r.transferType == TRANSFER_UNTAKE) {
                ResourceSlot untakeSlot = findResSlot(fp != null ? fp.slots : null, r.resourceId);
                int untakeRelSrc = releaseSource;
                if (untakeRelSrc < 0 && fromFlushPlan && untakeSlot != null && untakeSlot.lastReleaseSource >= 0) {
                    untakeRelSrc = untakeSlot.lastReleaseSource;
                }
                boolean cnScreenBlocked = (r.resourceId == RES_MAIN_AUDIO
                    && untakeSlot != null
                    && untakeSlot.cnReconciledPending
                    && ((liveSeeded && live.screenRestricted)
                        || isScreenConstraintHeldLocked(fp != null ? fp.slots : null)
                        || hasQueuedBorrowLocked(RES_MAIN_SCREEN)));
                if (cnScreenBlocked || isResourceBlockedForUntakeLocked(fp, r.resourceId, live, untakeRelSrc)) {
                    ResourceSlot slot = getOrCreateResSlot(fp.slots, r.resourceId);
                    if (r.resourceId == RES_MAIN_AUDIO && slot.cnReconciledPending) {
                        slot.holdInitialUnattributed = true;
                        slot.cnScreenInducedAudioBorrow = true;
                        slot.cnReconciledPending = false;
                    }
                    slot.deferredExposingBase = r;
                    if (!slot.hasAnyHold() && !hasQueuedBorrowLocked(r.resourceId)) {
                        recordLiveParkReasonLocked(slot, live);
                    } else {
                        clearLiveParkReasonLocked(slot);
                    }
                    Log.i(TAG, "park blocked UNTAKE at dispatch gen=" + fp.generation
                        + " resId=" + r.resourceId);
                    drop = true;
                }
            } else if (r != null && r.transferType == TRANSFER_UNBORROW) {
                ResourceSlot slot = findResSlot(fp != null ? fp.slots : null, r.resourceId);
                int relSrc = (fromFlushPlan && slot != null && slot.lastReleaseSource >= 0)
                    ? slot.lastReleaseSource
                    : classifyReason(batch.reason);
                boolean blocked = (slot != null && slot.hasAnyHold())
                    || hasQueuedBorrowLocked(r.resourceId)
                    || isReleaseVetoed(r.resourceId, relSrc, liveSeeded, live);
                if (blocked) {
                    Log.w(TAG, "drop blocked UNBORROW at dispatch gen="
                        + (fp != null ? fp.generation : -1L)
                        + " resId=" + r.resourceId + " src=" + relSrc);
                    if (slot != null && slot.baselineBorrowed && liveSeeded) {
                        if (r.resourceId == RES_MAIN_SCREEN && live.screenRestricted) {
                            slot.hold[SRC_CONSTRAINT] = true;
                        } else if (r.resourceId == RES_MAIN_AUDIO && live.audioRestricted) {
                            slot.hold[SRC_CONSTRAINT] = true;
                        }
                    }
                    if (r.resourceId == RES_MAIN_SCREEN && fp != null) {
                        if (fp.hasUi && fp.uiAutoRestore) {
                            /* Cancel only this plan's UI; do NOT bump shared uiIntentVersion
                             * so a newer valid paired restore or explicit tap queued after a
                             * renewal/release cycle survives. */
                            fp.uiCancelled = true;
                        }
                        if (fromFlushPlan) {
                            this.markFailedFlushPlanReleasesLocked(fp);
                            this.cancelDependentQueuedAutoUiLocked(0L);
                        } else if (queuedSeq > 0L) {
                            this.markFailedReleaseSeqLocked(queuedSeq);
                            this.cancelDependentQueuedAutoUiLocked(queuedSeq);
                        }
                    }
                    drop = true;
                }
            }
            if (drop) {
                if (kept == null) {
                    kept = new ArrayList();
                    for (int j = 0; j < i; j++) kept.add(batch.resources[j]);
                }
            } else if (kept != null) {
                kept.add(r);
            }
        }
        if (kept == null) return batch;
        if (kept.isEmpty() && batch.appStates.length == 0) return null;
        return new ModeBatch(toSnapArray(kept), batch.appStates, batch.reason);
    }

    private static ResourceSlot findResSlot(ArrayList slots, int resourceId) {
        if (slots == null) return null;
        for (int i = 0; i < slots.size(); i++) {
            ResourceSlot s = (ResourceSlot)slots.get(i);
            if (s.resourceId == resourceId) return s;
        }
        return null;
    }

    private static long appendBoundedSeq(ArrayList list, long seq, long floor) {
        if (seq <= 0L) return floor;
        Long key = new Long(seq);
        if (list.contains(key)) return floor;
        if (list.size() >= MAX_TRACKED_RELEASE_SEQS) {
            Long oldest = (Long)list.remove(0);
            if (oldest != null && oldest.longValue() > floor) {
                floor = oldest.longValue();
            }
        }
        list.add(key);
        return floor;
    }

    private void markFailedReleaseSeqLocked(long seq) {
        this.evictedFailedReleaseSeqFloor = appendBoundedSeq(
            this.failedReleaseSeqs, seq, this.evictedFailedReleaseSeqFloor
        );
    }

    private void markFailedFlushPlanReleasesLocked(FlushPlan fp) {
        if (fp == null) return;
        if (fp.evictedStartingReleaseFloor > this.evictedFailedReleaseSeqFloor) {
            this.evictedFailedReleaseSeqFloor = fp.evictedStartingReleaseFloor;
        }
        this.markFailedReleaseSeqsLocked(fp.coalescedScreenReleaseSeqs);
    }

    private void markFailedReleaseSeqsLocked(ArrayList seqs) {
        if (seqs == null) return;
        for (int i = 0; i < seqs.size(); i++) {
            Object item = seqs.get(i);
            if (item instanceof Long) {
                this.evictedFailedReleaseSeqFloor = appendBoundedSeq(
                    this.failedReleaseSeqs, ((Long)item).longValue(), this.evictedFailedReleaseSeqFloor
                );
            }
        }
    }

    private boolean isReleaseFailedLocked(long seq) {
        if (seq <= 0L) return false;
        if (seq <= this.evictedFailedReleaseSeqFloor) return true;
        return !this.failedReleaseSeqs.isEmpty() && this.failedReleaseSeqs.contains(new Long(seq));
    }

    private boolean consumeFailedReleaseSeqLocked(long seq) {
        if (seq <= 0L) return false;
        if (seq <= this.evictedFailedReleaseSeqFloor) return true;
        if (this.failedReleaseSeqs.isEmpty()) return false;
        int idx = this.failedReleaseSeqs.indexOf(new Long(seq));
        if (idx < 0) return false;
        this.failedReleaseSeqs.remove(idx);
        return true;
    }

    private static boolean hasInitialScreenBorrowIntent(ResourceSnap[] snaps) {
        if (snaps == null) return false;
        for (int i = 0; i < snaps.length; i++) {
            ResourceSnap s = snaps[i];
            if (s == null || s.resourceId != RES_MAIN_SCREEN) continue;
            /* On CN row 5 with SCREEN owner DEVICE (2), owner inversion turns
             * initial BORROW (3) into UNBORROW (4) while AUDIO stays BORROW (3). */
            if (s.transferType == TRANSFER_BORROW
                || (s.transferType == TRANSFER_UNBORROW && s.origOwner == 2)) {
                return true;
            }
        }
        return false;
    }

    private static boolean containsScreenBorrowOrTake(ResourceSnap[] snaps) {
        if (snaps == null) return false;
        for (int i = 0; i < snaps.length; i++) {
            ResourceSnap r = snaps[i];
            if (r == null || r.resourceId != RES_MAIN_SCREEN) continue;
            if (r.transferType == TRANSFER_BORROW
                || (r.transferType == TRANSFER_TAKE && r.origOwner == 1)) {
                return true;
            }
        }
        return false;
    }

    private static boolean containsAudioUntake(ResourceSnap[] snaps) {
        if (snaps == null) return false;
        for (int i = 0; i < snaps.length; i++) {
            if (snaps[i] != null && snaps[i].resourceId == RES_MAIN_AUDIO
                && snaps[i].transferType == TRANSFER_UNTAKE) {
                return true;
            }
        }
        return false;
    }

    private static void clearCnReconciledAfterSendLocked(FlushPlan fp, ResourceSnap[] sent) {
        if (fp == null || !containsAudioUntake(sent)) return;
        ResourceSlot aSlot = findResSlot(fp.slots, RES_MAIN_AUDIO);
        if (aSlot != null && aSlot.cnReconciledPending) {
            aSlot.cnReconciledPending = false;
            aSlot.cnScreenInducedAudioBorrow = false;
        }
    }

    private static void restoreCnReconciledOnThrowLocked(FlushPlan fp, ResourceSnap[] failed) {
        if (fp == null || !containsAudioUntake(failed)) return;
        ResourceSlot aSlot = findResSlot(fp.slots, RES_MAIN_AUDIO);
        if (aSlot != null && aSlot.cnReconciledPending) {
            aSlot.holdInitialUnattributed = true;
            aSlot.cnScreenInducedAudioBorrow = true;
            aSlot.cnReconciledPending = false;
        }
    }

    private boolean isActiveScreenConstraintHeldLocked() {
        int sIdx = findDeferredBaseIndexLocked(RES_MAIN_SCREEN);
        if (sIdx < 0) return false;
        DeferredBase sdb = (DeferredBase)this.activeDeferredBases.get(sIdx);
        return sdb.hold[SRC_CONSTRAINT];
    }

    private static boolean isScreenConstraintHeldLocked(ArrayList slots) {
        ResourceSlot s = findResSlot(slots, RES_MAIN_SCREEN);
        return s != null && s.hold[SRC_CONSTRAINT];
    }

    private void bumpHoldRevisionsLocked(ResourceSnap[] snaps) {
        if (snaps == null) return;
        for (int i = 0; i < snaps.length; i++) {
            ResourceSnap r = snaps[i];
            if (r == null || r.transferType != TRANSFER_BORROW) continue;
            if (r.resourceId == RES_MAIN_SCREEN) {
                this.screenHoldRevision++;
            } else if (r.resourceId == RES_MAIN_AUDIO) {
                this.audioHoldRevision++;
            } else {
                this.otherHoldRevision++;
            }
        }
    }

    private boolean hasHoldRevChangedLocked(
        long sRev,
        long aRev,
        long oRev,
        boolean watchS,
        boolean watchA,
        boolean watchO
    ) {
        return (watchS && this.screenHoldRevision != sRev)
            || (watchA && this.audioHoldRevision != aRev)
            || (watchO && this.otherHoldRevision != oRev);
    }

    private static void clearLiveParkReasonLocked(ResourceSlot slot) {
        slot.parkedByLiveScreenRestriction = false;
        slot.parkedByLiveAudioRestriction = false;
        slot.parkedByLiveAudioPause = false;
    }

    private static void recordLiveParkReasonLocked(ResourceSlot slot, LiveState live) {
        clearLiveParkReasonLocked(slot);
        if (live == null || !live.seeded) return;
        if (slot.resourceId == RES_MAIN_SCREEN) {
            slot.parkedByLiveScreenRestriction = live.screenRestricted;
        } else if (slot.resourceId == RES_MAIN_AUDIO) {
            slot.parkedByLiveAudioRestriction = live.audioRestricted;
            slot.parkedByLiveAudioPause = live.audioPausedOrMuted;
        }
    }

    private static void recordLiveParkReasonLocked(DeferredBase db, LiveState live) {
        db.parkedByLiveScreenRestriction = false;
        db.parkedByLiveAudioRestriction = false;
        db.parkedByLiveAudioPause = false;
        if (live == null || !live.seeded) return;
        if (db.resourceId == RES_MAIN_SCREEN) {
            db.parkedByLiveScreenRestriction = live.screenRestricted;
        } else if (db.resourceId == RES_MAIN_AUDIO) {
            db.parkedByLiveAudioRestriction = live.audioRestricted;
            db.parkedByLiveAudioPause = live.audioPausedOrMuted;
        }
    }

    private static boolean matchesLiveParkReleaseSource(ResourceSlot slot, int source) {
        return matchesLiveParkFlags(
            slot.resourceId,
            slot.parkedByLiveScreenRestriction,
            slot.parkedByLiveAudioRestriction,
            slot.parkedByLiveAudioPause,
            source
        );
    }

    private static boolean matchesLiveParkReleaseSource(DeferredBase db, int source) {
        return matchesLiveParkFlags(
            db.resourceId,
            db.parkedByLiveScreenRestriction,
            db.parkedByLiveAudioRestriction,
            db.parkedByLiveAudioPause,
            source
        );
    }

    private static boolean matchesLiveParkFlags(
        int resourceId,
        boolean screenRes,
        boolean audioRes,
        boolean audioPause,
        int source
    ) {
        if (!screenRes && !audioRes && !audioPause) {
            return true;
        }
        if (resourceId == RES_MAIN_SCREEN) {
            return screenRes && (source == SRC_CONSTRAINT || source == SRC_RAW_RVC);
        }
        if (resourceId == RES_MAIN_AUDIO) {
            return (audioRes && source == SRC_CONSTRAINT)
                || (audioPause && source == SRC_AUDIO_PAUSE);
        }
        return false;
    }

    private boolean isResourceBlockedForUntakeLocked(
        FlushPlan fp,
        int resourceId,
        LiveState live,
        int releaseSource
    ) {
        if (isResourceLiveBlocked(resourceId, live, releaseSource)) return true;
        if (hasQueuedBorrowLocked(resourceId)) return true;
        if (fp != null) {
            for (int i = 0; i < fp.slots.size(); i++) {
                ResourceSlot s = (ResourceSlot)fp.slots.get(i);
                if (s.resourceId == resourceId && s.hasAnyHold()) return true;
            }
        }
        return false;
    }

    private static boolean isResourceLiveBlocked(int resourceId, LiveState live, int releaseSource) {
        if (live == null || !live.seeded) return false;
        if (resourceId == RES_MAIN_SCREEN) return live.screenRestricted;
        if (resourceId == RES_MAIN_AUDIO) {
            return live.audioRestricted
                || (live.audioPausedOrMuted && releaseSource != SRC_AUDIO_PAUSE);
        }
        return false;
    }

    private boolean hasQueuedBorrowLocked(int resourceId) {
        for (int i = 0; i < this.queue.size(); i++) {
            Object item = this.queue.get(i);
            if (!(item instanceof QueuedSend)) continue;
            QueuedSend qs = (QueuedSend)item;
            if (qs.isUi || qs.seq <= this.latestResetSeq || qs.batch == null) continue;
            if (qs.checkGeneration && qs.generation != this.generation) continue;
            for (int j = 0; j < qs.batch.resources.length; j++) {
                ResourceSnap r = qs.batch.resources[j];
                if (r != null && r.resourceId == resourceId && r.transferType == TRANSFER_BORROW) {
                    return true;
                }
            }
        }
        return false;
    }

    private static boolean containsScreenUnborrow(ResourceSnap[] snaps) {
        if (snaps == null) return false;
        for (int i = 0; i < snaps.length; i++) {
            if (snaps[i] != null && snaps[i].resourceId == RES_MAIN_SCREEN
                && snaps[i].transferType == TRANSFER_UNBORROW) {
                return true;
            }
        }
        return false;
    }

    private boolean isUiInScopeLocked(QueuedSend qs, long epoch, boolean behindStart, long gen) {
        if (!qs.isUi || qs.seq <= this.latestResetSeq || qs.bindingEpoch != epoch) return false;
        if (behindStart) {
            return qs.checkGeneration && qs.generation == gen;
        }
        return !qs.checkGeneration;
    }

    private boolean hasQueuedExplicitUiInScopeLocked(long epoch, boolean behindStart, long gen) {
        for (int i = this.queue.size() - 1; i >= 0; i--) {
            Object item = this.queue.get(i);
            if (!(item instanceof QueuedSend)) continue;
            QueuedSend qs = (QueuedSend)item;
            if (qs.seq <= this.latestResetSeq || qs.bindingEpoch != epoch) continue;
            if (!qs.isUi && qs.batch != null && containsScreenMainUnitTake(qs.batch.resources)) {
                /* Do not hoist an older explicit tap past an intervening manual menu exit. */
                return false;
            }
            if (!qs.uiAutoRestore && isUiInScopeLocked(qs, epoch, behindStart, gen)) return true;
        }
        return false;
    }

    private static boolean containsScreenMainUnitTake(ResourceSnap[] snaps) {
        if (snaps == null) return false;
        for (int i = 0; i < snaps.length; i++) {
            ResourceSnap r = snaps[i];
            if (r != null && r.resourceId == RES_MAIN_SCREEN
                && r.transferType == TRANSFER_TAKE && r.origOwner == 1) {
                return true;
            }
        }
        return false;
    }

    private long findPendingExplicitUrlSeqInScopeLocked(long epoch, boolean behindStart, long gen) {
        for (int i = this.queue.size() - 1; i >= 0; i--) {
            Object item = this.queue.get(i);
            if (item instanceof QueuedSend) {
                QueuedSend qs = (QueuedSend)item;
                if (!qs.uiAutoRestore && isUiInScopeLocked(qs, epoch, behindStart, gen)) {
                    return qs.capturedUrlSeq;
                }
            }
        }
        return 0L;
    }

    private void dropQueuedUiInScopeLocked(long epoch, boolean behindStart, long gen) {
        for (int i = this.queue.size() - 1; i >= 0; i--) {
            Object item = this.queue.get(i);
            if (item instanceof QueuedSend && isUiInScopeLocked((QueuedSend)item, epoch, behindStart, gen)) {
                this.queue.remove(i);
            }
        }
    }

    private boolean hasQueuedExplicitUiLocked() {
        for (int i = 0; i < this.queue.size(); i++) {
            Object item = this.queue.get(i);
            if (item instanceof QueuedSend) {
                QueuedSend qs = (QueuedSend)item;
                if (qs.isUi && !qs.uiAutoRestore && qs.seq > this.latestResetSeq) return true;
            }
        }
        return false;
    }

    private long findPendingExplicitUrlSeqLocked() {
        for (int i = this.queue.size() - 1; i >= 0; i--) {
            Object item = this.queue.get(i);
            if (item instanceof QueuedSend) {
                QueuedSend qs = (QueuedSend)item;
                if (qs.isUi && !qs.uiAutoRestore && qs.seq > this.latestResetSeq) {
                    return qs.capturedUrlSeq;
                }
            }
        }
        if (this.pendingFlush != null && !this.pendingFlush.uiSent && this.pendingFlush.hasUi
            && !this.pendingFlush.uiCancelled && !this.pendingFlush.uiAutoRestore) {
            return this.pendingFlush.uiCapturedUrlSeq;
        }
        return 0L;
    }

    private void cancelDependentQueuedAutoUiLocked(long failedSeq) {
        for (int i = this.queue.size() - 1; i >= 0; i--) {
            Object item = this.queue.get(i);
            if (item instanceof QueuedSend) {
                QueuedSend qs = (QueuedSend)item;
                if (qs.isUi && qs.uiAutoRestore
                    && (qs.dependsOnSeq == failedSeq || qs.dependsOnSeq == 0L)) {
                    this.queue.remove(i);
                }
            }
        }
    }

    private static ArrayList copySlots(ArrayList slots) {
        ArrayList out = new ArrayList(slots.size());
        for (int i = 0; i < slots.size(); i++) {
            out.add(((ResourceSlot)slots.get(i)).copy());
        }
        return out;
    }

    private void dropQueuedUiLocked() {
        for (int i = this.queue.size() - 1; i >= 0; i--) {
            Object item = this.queue.get(i);
            if (item instanceof QueuedSend && ((QueuedSend)item).isUi) {
                this.queue.remove(i);
            }
        }
    }

    private static ResourceSlot getOrCreateResSlot(ArrayList list, int resourceId) {
        for (int i = 0; i < list.size(); i++) {
            ResourceSlot s = (ResourceSlot)list.get(i);
            if (s.resourceId == resourceId) return s;
        }
        ResourceSlot s = new ResourceSlot(resourceId);
        list.add(s);
        return s;
    }

    private static AppSlot getOrCreateAppSlot(ArrayList list, int appStateId) {
        for (int i = 0; i < list.size(); i++) {
            AppSlot s = (AppSlot)list.get(i);
            if (s.appStateId == appStateId) return s;
        }
        AppSlot s = new AppSlot(appStateId);
        list.add(s);
        return s;
    }

    private static ResourceSnap[] toSnapArray(ArrayList list) {
        if (list.isEmpty()) return EMPTY_RES;
        ResourceSnap[] out = new ResourceSnap[list.size()];
        for (int i = 0; i < list.size(); i++) {
            out[i] = (ResourceSnap)list.get(i);
        }
        return out;
    }

    private static AppSnap[] toAppArray(ArrayList list) {
        if (list.isEmpty()) return EMPTY_APP;
        AppSnap[] out = new AppSnap[list.size()];
        for (int i = 0; i < list.size(); i++) {
            out[i] = (AppSnap)list.get(i);
        }
        return out;
    }

    private static String formatResSnaps(ResourceSnap[] snaps) {
        if (snaps == null || snaps.length == 0) return "[]";
        StringBuffer sb = new StringBuffer();
        sb.append('[');
        for (int i = 0; i < snaps.length; i++) {
            if (i > 0) sb.append(',');
            ResourceSnap s = snaps[i];
            sb.append(s.resourceId).append(':').append(s.transferType)
                .append("(p").append(s.transferPriority)
                .append(",u").append(s.unborrowConstraint)
                .append(",o").append(s.origOwner).append(')');
        }
        sb.append(']');
        return sb.toString();
    }
}
