#include "altscreen_sink_fixture.h"

/* ---- wedged-core fatal harness ------------------------------------------- */
static const char *test_fatal_path(void) { return getenv("ALT_FATAL_STATE"); }
static void write_marker(unsigned deaths, unsigned long long last_ms) {
    FILE *f = fopen(test_fatal_path(), "w");
    assert(f);
    fprintf(f, "v1 %llu %u test\n", last_ms, deaths);
    fclose(f);
}
static char marker_reason[96];
static unsigned read_marker_deaths(void) {
    FILE *f = fopen(test_fatal_path(), "r");
    char tag[8] = {0}, *reason = marker_reason;
    memset(marker_reason, 0, sizeof(marker_reason));
    unsigned long long last = 0;
    unsigned deaths = 0;
    int ok;
    if (!f) return 0;
    ok = fscanf(f, "%7s %llu %u %95s", tag, &last, &deaths, reason) == 4;
    fclose(f);
    return ok ? deaths : 0;
}
static void clear_fatal_state(void) {
    unlink(test_fatal_path());
    unlink(getenv("ALT_FATAL_SLOG"));
}
static void *fatal_exit_a(void *unused) {
    (void)unused;
    av_sink_fatal_exit(86, "double_a");
    return NULL;
}
static void *fatal_exit_b(void *unused) {
    (void)unused;
    av_sink_fatal_exit(86, "double_b");
    return NULL;
}

/* The whole wedged-core contract on top of the live sink code.  Saves and
 * restores the sink/counter state: later sections continue from the healthy
 * started-decoder fixture this file set up before calling us. */
static void fatal_hardening(void) {
    const uint8_t config[] = {0,0,0,1,0x67,0x11,0,0,1,0x68,0x22};
    unsigned before_inits, base_submissions;
    int status;
    pid_t child;
    ScreenSink saved = g_ss;
    unsigned saved_inits = init_attempts, saved_submissions = submissions;

    /* (1) Vendor Timeout/Hardware/Invalid classify ONLY while starting or
     * decoding.  During OUR teardown the component is being forced down and
     * its errors are renderer-local (InvalidState 0x8000100A included). */
    g_ss.coreFatal = 0;
    g_ss.callbacksClosing = 1;
    _OnEvent(&component, &g_ss, OMX_EventError, 0x8000100A, 0, NULL);
    _OnEvent(&component, &g_ss, OMX_EventError, 0x8000101A, 0, NULL);
    assert(!g_ss.coreFatal); /* latched as omxError, not classified */
    assert(g_ss.omxError);
    g_ss.callbacksClosing = 0;
    _OnEvent(&component, &g_ss, OMX_EventError, 0x80001011, 0, NULL);
    assert(g_ss.coreFatal);
    g_ss.coreFatal = 0;
    g_ss.omxError = 0;

    /* (2) coreFatal -> guarded fatal exit; never any OMX teardown call.  The
     * fixture's FreeHandle/GetHandle stubs assert(0), so a single component
     * touch would abort the child with SIGABRT instead of a clean 86. */
    clear_fatal_state();
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        g_ss.coreFatal = 1;
        g_ss.decoder = &component;
        g_ss.started = g_ss.running = 0;
        av_sink_frame(config, sizeof(config), 1000);
        _exit(55); /* must not reach */
    }
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 86);
    assert(read_marker_deaths() == 1 && !strcmp(marker_reason, "core_fatal"));
    clear_fatal_state();

    /* (2b) The core dies mid-session and the phone leaves before the next
     * frame: session end must not tear down OMX on it nor forget the death. */
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        g_ss.coreFatal = 0;
        g_ss.callbacksClosing = 0;
        g_ss.decoder = &component;
        g_ss.started = g_ss.running = 1;
        _OnEvent(&component, &g_ss, OMX_EventError, 0x80001011, 0, NULL);
        component.SendCommand = NULL; /* any OMX touch crashes the child */
        av_sink_session_end();
        _exit(55); /* must not reach */
    }
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 86);
    assert(read_marker_deaths() == 1 && !strcmp(marker_reason, "core_fatal"));
    clear_fatal_state();

    /* (2c) Start-phase classification: only a state edge that never comes
     * (-2) is core-class, an ordinary error event (-1) is not. */
    g_ss.omxError = 0; g_ss.stateReached = 0;
    assert(_WaitState(&g_ss, OMX_StateIdle, 20) == -2);
    assert(_WaitState(&g_ss, OMX_StateIdle, 20) == -1); /* error latched */
    g_ss.omxError = 0;

    /* (3) Wedged teardown: the OMX section runs on a helper under the
     * deadline; a blocked SendCommand must end in marker/evidence/_exit(86)
     * with the stage in the reason, and FreeHandle/OMX_Deinit must never run
     * (FreeHandle stub asserts). */
    clear_fatal_state();
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        OMX_BUFFERHEADERTYPE out0 = {0};
        OMX_BUFFERHEADERTYPE *outs[] = {&out0};
        assert(setenv("ALT_TEARDOWN_DEADLINE_MS", "400", 1) == 0);
        block_send_command = 1;
        teardown_freebufs = 0;
        component.SendCommand = stub_send;
        component.FreeBuffer = stub_freebuf;
        g_ss.decoder = &component;
        g_ss.omxInitialized = 1;
        g_ss.started = g_ss.running = 1;
        g_ss.callbacksClosing = 0;
        g_ss.inBufs = inputs; g_ss.nInBufs = 1;
        g_ss.outBufs = outs;  g_ss.nOutBufs = 1;
        _Teardown(&g_ss, 0);
        _exit(55); /* must not reach */
    }
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 86);
    assert(read_marker_deaths() == 1);
    clear_fatal_state();
    block_send_command = 0;
    g_ss.decoder = NULL;
    g_ss.omxInitialized = 0;
    g_ss.started = g_ss.running = 0;

    /* (4) One real death counts once, even when two watchdogs race into the
     * fatal path (88 at 1.5s + 93 at 3.5s on shutdown). */
    clear_fatal_state();
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        pthread_t a, b;
        assert(pthread_create(&a, NULL, fatal_exit_a, NULL) == 0);
        assert(pthread_create(&b, NULL, fatal_exit_b, NULL) == 0);
        pthread_join(a, NULL);
        pthread_join(b, NULL);
        _exit(55);
    }
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 86);
    assert(read_marker_deaths() == 1);
    clear_fatal_state();

    /* (5) Backoff / degrade / reboot-reset swallow frames with 0 — the
     * transport, hook IDR requests and STATUS 0 stay alive; only the decoder
     * start is deferred.  Expired backoff and reboot-reset proceed and pay
     * one bounded OMX_Init attempt each. */
    g_ss.started = g_ss.running = 0;
    g_ss.decoder = NULL;
    g_ss.inBufs = NULL; g_ss.freeIn = NULL; g_ss.nInBufs = 0;
    g_ss.outBufs = NULL; g_ss.nOutBufs = 0;
    g_ss.omxInitialized = 0;
    g_ss.startFails = 0; g_ss.retryAfterMs = 0;
    g_ss.coreFatal = 0; g_ss.omxError = 0;
    g_ss.configLen = 0; g_ss.fedConfig = 0; g_ss.needsIDR = 1;
    before_inits = init_attempts;
    base_submissions = submissions;

    write_marker(1, _NowMs());
    assert(av_sink_frame(config, sizeof(config), 1000) == 0);
    assert(init_attempts == before_inits && submissions == base_submissions);

    write_marker(1, _NowMs() - ALT_FATAL_BACKOFF_MS - 1000ULL);
    assert(av_sink_frame(config, sizeof(config), 1000) < 0);
    assert(init_attempts == before_inits + 1);

    write_marker(ALT_FATAL_DEATHS_MAX, _NowMs());
    assert(av_sink_frame(config, sizeof(config), 1000) == 0);
    assert(init_attempts == before_inits + 1);
    clear_fatal_state(); /* degraded is sticky without re-reading the marker */
    assert(av_sink_frame(config, sizeof(config), 1000) == 0);
    assert(init_attempts == before_inits + 1);
    g_fatal_degraded = 0; /* a new process after the reboot */

    /* Future last-death timestamp = CLOCK_MONOTONIC restarted = reboot. */
    write_marker(1, _NowMs() + 86400000ULL);
    assert(av_sink_frame(config, sizeof(config), 1000) < 0);
    assert(init_attempts == before_inits + 2);
    clear_fatal_state();
    g_ss.startFails = 0; g_ss.retryAfterMs = 0;

    /* (6) A presented frame proves recovery: the death budget resets. */
    write_marker(1, _NowMs());
    g_fatal_present_reset_done = 0;
    _FatalNotePresented();
    assert(read_marker_deaths() == 0);
    clear_fatal_state();

    /* Restore the healthy started-decoder fixture for the sections that
     * follow.  The struct copy carries the sync primitives' bytes; since no
     * thread held the lock at snapshot time they are valid, but re-init them
     * anyway. */
    g_ss = saved;
    pthread_mutex_destroy(&g_ss.lock);
    pthread_mutex_init(&g_ss.lock, NULL);
    pthread_cond_destroy(&g_ss.cond);
    _CondInit(&g_ss.cond);
    init_attempts = saved_inits;
    submissions = saved_submissions;
    clear_fatal_state();
}

static OMX_BUFFERHEADERTYPE *sync_fbd_buf;
static OMX_ERRORTYPE submit_with_sync_fbd(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE *b) {
    OMX_ERRORTYPE rc = submit(h, b);
    if (rc == OMX_ErrorNone && sync_fbd_buf)
        _OnFillDone(h, &g_ss, sync_fbd_buf);
    return rc;
}
static OMX_ERRORTYPE submit_with_sync_omx_err(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE *b) {
    OMX_ERRORTYPE rc = submit(h, b);
    if (rc == OMX_ErrorNone)
        _OnEvent(h, &g_ss, OMX_EventError, (OMX_U32)OMX_ErrorUndefined, 0, NULL);
    return rc;
}
static volatile int poll_race_stop;
static void *poll_snapshot_race_thread(void *unused) {
    (void)unused;
    while (!__atomic_load_n(&poll_race_stop, __ATOMIC_ACQUIRE)) {
        int r = 0, l = 0, s = 0;
        av_sink_present_snapshot(&r, &l, &s);
        assert(!(s && !r));
        (void)av_sink_output_stalled();
    }
    return NULL;
}

static void silent_output_stall(void) {
    const uint8_t idr[]    = {0, 0, 0, 1, 0x65, 0x55};
    const uint8_t pframe[] = {0, 0, 0, 1, 0x41, 0x66};
    const uint8_t aud[]    = {0, 0, 0, 1, 0x09, 0x10};
    OMX_BUFFERHEADERTYPE b = {0};
    OMX_BUFFERHEADERTYPE *out[] = {&b};
    ScreenSink saved = g_ss;

    g_ss.outBufs = out;
    g_ss.nOutBufs = 1;
    g_ss.winReady = g_ss.running = g_ss.started = 1;
    g_ss.callbacksClosing = g_ss.omxError = g_ss.presentStop = 0;
    g_ss.bitstreamStallArmed = 0;
    g_ss.presentRecoveryPending = 0;
    g_ss.presentFlightActive = 0;
    g_ss.needsIDR = 0;
    g_ss.fedConfig = 1;
    g_ss.outputFilled = g_ss.outputNonEmptyFilled = g_ss.outputEmptyFilled = 0;
    g_ss.outputPosted = 0;
    g_ss.presentationHealthy = 0;
    g_ss.silentRestartAtMs = 0;
    g_ss.loaderHoldStartedMs = g_ss.loaderHoldUntilMs = 0;
    _ClearSilentStallLocked(&g_ss);
    gpu_block = 0;
    gpu_error = 0;
    transition_until_present = 0;
    b.nFlags = 0;
    b.nFilledLen = 1024;
    assert(_StartPresentThread(&g_ss) == 0);

    /* Seed one valid presented picture (post-flight steady state). */
    present_and_wait(&b);
    assert(g_ss.outputNonEmptyFilled == 1 && g_ss.outputPosted == 1 &&
           av_sink_video_ready() && !av_sink_output_stalled());

    /* (1) Stage 1 soft stall: 11 pics even after >2s do NOT arm; 12th pic + >=2s arms
     *     soft stall while preserving av_sink_video_ready() == 1 (no Java VIDEO_OFF). */
    for (unsigned i = 0; i < 11; ++i)
        assert(av_sink_frame(pframe, sizeof(pframe), 1000) == 0);
    g_ss.silentStallSinceMs = _NowMs() - 2500ULL;
    assert(!av_sink_output_stalled() && av_sink_video_ready() && !g_ss.omxError);
    assert(av_sink_frame(pframe, sizeof(pframe), 1000) == 0);
    assert(av_sink_output_stalled() && av_sink_video_ready() && !g_ss.omxError);

    /* (2) Empty FBD (nFilledLen == 0) and non-picture AUD do NOT clear or advance stall. */
    b.nFilledLen = 0;
    present_and_wait(&b);
    assert(g_ss.outputEmptyFilled == 1 && av_sink_output_stalled());
    assert(av_sink_frame(aud, sizeof(aud), 1000) == 0);
    assert(g_ss.silentStallSoftPics == 0);

    /* (3) Valid non-empty FBD immediately clears soft stall without omxError. */
    b.nFilledLen = 1024;
    present_and_wait(&b);
    assert(!av_sink_output_stalled() && g_ss.silentStallPics == 0 && !g_ss.omxError);

    /* (4) Synchronous non-empty FBD during OMX_EmptyThisBuffer never counts as unanswered. */
    sync_fbd_buf = &b;
    component.EmptyThisBuffer = submit_with_sync_fbd;
    for (unsigned i = 0; i < 15; ++i) {
        unsigned target = recycled + 1;
        assert(av_sink_frame(pframe, sizeof(pframe), 1000) == 0);
        wait_recycled(target);
    }
    component.EmptyThisBuffer = submit;
    sync_fbd_buf = NULL;
    assert(g_ss.silentStallPics == 0 && !av_sink_output_stalled() && !g_ss.omxError);

    /* (5) Idle-gap reset (>1500 ms) and idle expiry on av_sink_output_stalled(). */
    for (unsigned i = 0; i < 11; ++i)
        assert(av_sink_frame(pframe, sizeof(pframe), 1000) == 0);
    g_ss.silentStallSinceMs = _NowMs() - 2500ULL;
    assert(av_sink_frame(pframe, sizeof(pframe), 1000) == 0);
    assert(av_sink_output_stalled());
    g_ss.silentStallLastPicMs = _NowMs() - (ALT_SILENT_STALL_GAP_MS + 10ULL);
    assert(!av_sink_output_stalled() && !g_ss.silentStallSoft && g_ss.silentStallPics == 0);

    for (unsigned i = 0; i < 10; ++i)
        assert(av_sink_frame(pframe, sizeof(pframe), 1000) == 0);
    g_ss.silentStallLastPicMs = _NowMs() - (ALT_SILENT_STALL_GAP_MS + 10ULL);
    for (unsigned i = 0; i < 10; ++i)
        assert(av_sink_frame(pframe, sizeof(pframe), 1000) == 0);
    assert(g_ss.silentStallPics == 10 && !av_sink_output_stalled());
    _ClearSilentStallLocked(&g_ss);

    /* (6) Flight-active exclusion: never arms during Apple flight. */
    g_ss.presentFlightActive = 1;
    for (unsigned i = 0; i < 15; ++i)
        assert(av_sink_frame(pframe, sizeof(pframe), 1000) == 0);
    assert(g_ss.silentStallPics == 0 && !av_sink_output_stalled());
    g_ss.presentFlightActive = 0;

    /* (7) Stage 2 hard escalation: 12 more pics + >=3000 ms after soft -> returns -1
     *     immediately on the triggering picture, latches omxError, arms 30s cooldown. */
    for (unsigned i = 0; i < 11; ++i)
        assert(av_sink_frame(pframe, sizeof(pframe), 1000) == 0);
    g_ss.silentStallSinceMs = _NowMs() - 2500ULL;
    assert(av_sink_frame(pframe, sizeof(pframe), 1000) == 0);
    assert(av_sink_output_stalled());
    for (unsigned i = 0; i < 11; ++i)
        assert(av_sink_frame(pframe, sizeof(pframe), 1000) == 0);
    g_ss.silentStallSoftSinceMs = _NowMs() - 3100ULL;
    assert(av_sink_frame(idr, sizeof(idr), 1000) < 0);
    assert(g_ss.omxError && !g_ss.silentStallSoft &&
           g_ss.silentRestartAtMs != 0 && g_ss.silentStallSoftIdrs == 1);

    /* (8) 30 s cooldown across reconnects: keeps soft recovery active, suppresses second
     *     hard restart until cooldown expires, then restarts on fresh input. */
    g_ss.omxError = 0;
    _ClearSilentStallLocked(&g_ss);
    for (unsigned i = 0; i < 11; ++i)
        assert(av_sink_frame(pframe, sizeof(pframe), 1000) == 0);
    g_ss.silentStallSinceMs = _NowMs() - 2500ULL;
    assert(av_sink_frame(pframe, sizeof(pframe), 1000) == 0);
    assert(av_sink_output_stalled());
    for (unsigned i = 0; i < 11; ++i)
        assert(av_sink_frame(pframe, sizeof(pframe), 1000) == 0);
    g_ss.silentStallSoftSinceMs = _NowMs() - 3100ULL;
    assert(av_sink_frame(pframe, sizeof(pframe), 1000) == 0);
    assert(!g_ss.omxError && av_sink_output_stalled() && g_ss.silentRestartCooldownLogged);
    g_ss.silentRestartAtMs = _NowMs() - (ALT_SILENT_RESTART_COOLDOWN_MS + 10ULL);
    assert(av_sink_frame(pframe, sizeof(pframe), 1000) < 0 && g_ss.omxError);

    /* (9) Startup before first FBD: protected during loader hold & single static IDR;
     *     hard-restarts after 12 pics + >=5000 ms once loader hold has expired. */
    g_ss.omxError = 0;
    g_ss.outputFilled = g_ss.outputNonEmptyFilled = g_ss.outputEmptyFilled = 0;
    g_ss.outputPosted = 0;
    g_ss.presentationHealthy = 0;
    g_ss.needsIDR = 1;
    g_ss.silentRestartAtMs = 0;
    _ClearSilentStallLocked(&g_ss);
    g_ss.loaderHoldStartedMs = _NowMs();
    g_ss.loaderHoldUntilMs = _NowMs() + 5000ULL;
    assert(av_sink_frame(idr, sizeof(idr), 1000) == 0 && !g_ss.needsIDR);
    for (unsigned i = 0; i < 15; ++i)
        assert(av_sink_frame(pframe, sizeof(pframe), 1000) == 0);
    assert(g_ss.silentStallPics == 0 && !g_ss.omxError);
    g_ss.loaderHoldUntilMs = 0;
    assert(av_sink_frame(idr, sizeof(idr), 1000) == 0);
    g_ss.silentStallSinceMs = _NowMs() - 6000ULL;
    assert(g_ss.silentStallPics == 1 && !g_ss.omxError); /* single static IDR protected */
    for (unsigned i = 0; i < 10; ++i)
        assert(av_sink_frame(pframe, sizeof(pframe), 1000) == 0);
    assert(!g_ss.omxError);
    assert(av_sink_frame(pframe, sizeof(pframe), 1000) < 0 && g_ss.omxError);

    /* (10) Bitstream-stall idle-gap rebase: StreamCorrupt + 1 P + 20 s idle + IDR must
     *      NOT kill the recovery IDR before asynchronous decode can run. */
    g_ss.omxError = 0;
    g_ss.outputNonEmptyFilled = 1;
    g_ss.outputPosted = 1;
    g_ss.presentationHealthy = 1;
    g_ss.bitstreamStallArmed = 0;
    g_ss.bitstreamStallSinceMs = 0;
    g_ss.bitstreamStallLastPicMs = 0;
    _ClearSilentStallLocked(&g_ss);
    _OnEvent(&component, &g_ss, OMX_EventError, (OMX_U32)OMX_ErrorStreamCorrupt, 0, NULL);
    assert(g_ss.bitstreamStallArmed && !g_ss.omxError);
    assert(av_sink_frame(pframe, sizeof(pframe), 1000) == 0 && !g_ss.omxError);
    assert(g_ss.bitstreamStallSinceMs != 0 && g_ss.bitstreamStallLastPicMs != 0);
    g_ss.bitstreamStallSinceMs = _NowMs() - 20000ULL;
    g_ss.bitstreamStallLastPicMs = _NowMs() - 20000ULL;
    assert(av_sink_frame(idr, sizeof(idr), 1000) == 0 && !g_ss.omxError);
    /* (10b) A 2nd unanswered recovery IDR >2s later in a static scene MUST NOT
     *       rebase indefinitely — restart the dead decoder instead. */
    g_ss.bitstreamStallSinceMs = _NowMs() - 2100ULL;
    g_ss.bitstreamStallLastPicMs = _NowMs() - 2100ULL;
    assert(av_sink_frame(idr, sizeof(idr), 1000) < 0 && g_ss.omxError);

    /* (11) Failed first post + no further FBD: after the failed draw returns
     *      (GPUfails=1, healthy=0, pending=0, presentGpuInFlight=0), the
     *      conservative hard-only watch catches a stalled decoder (12 pics + 5s),
     *      while an in-progress GPU draw (presentGpuInFlight=1) stays excluded. */
    g_ss.omxError = 0;
    g_ss.bitstreamStallArmed = 0;
    g_ss.outputFilled = g_ss.outputNonEmptyFilled = g_ss.outputEmptyFilled = 0;
    g_ss.outputPosted = 0;
    g_ss.presentConsecutiveFails = 0;
    g_ss.presentRecoveryPending = 0;
    g_ss.presentationHealthy = 0;
    g_ss.silentRestartAtMs = 0;
    _ClearSilentStallLocked(&g_ss);
    gpu_error = 1;
    b.nFilledLen = 1024;
    present_and_wait(&b);
    gpu_error = 0;
    assert(g_ss.outputNonEmptyFilled == 1 && g_ss.outputPosted == 0 &&
           !g_ss.presentationHealthy && !g_ss.presentRecoveryPending &&
           !g_ss.presentGpuInFlight && g_ss.presentCount == 0);
    pthread_mutex_lock(&g_ss.lock);
    g_ss.presentGpuInFlight = 1;
    pthread_mutex_unlock(&g_ss.lock);
    for (unsigned i = 0; i < 15; ++i)
        assert(av_sink_frame(pframe, sizeof(pframe), 1000) == 0);
    assert(g_ss.silentStallPics == 0 && !g_ss.omxError);
    pthread_mutex_lock(&g_ss.lock);
    g_ss.presentGpuInFlight = 0;
    pthread_mutex_unlock(&g_ss.lock);
    for (unsigned i = 0; i < 11; ++i)
        assert(av_sink_frame(pframe, sizeof(pframe), 1000) == 0);
    /* An empty FBD (nFilledLen == 0) must NOT reset the unhealthy stall watch. */
    b.nFilledLen = 0;
    present_and_wait(&b);
    b.nFilledLen = 1024;
    assert(g_ss.silentStallPics == 11);
    g_ss.silentStallSinceMs = _NowMs() - 5100ULL;
    assert(av_sink_frame(idr, sizeof(idr), 1000) < 0 && g_ss.omxError);

    /* (12) Post-StreamCorrupt failed draw: 1 valid FBD disarms bitstream recovery,
     *      its GPU draw fails once (healthy=0, pending=0), then no further FBD ->
     *      unhealthy hard-only watch catches it instead of stalling forever. */
    g_ss.omxError = 0;
    g_ss.presentConsecutiveFails = 0;
    g_ss.presentRecoveryPending = 0;
    g_ss.presentationHealthy = 1;
    g_ss.outputPosted = 1;
    g_ss.silentRestartAtMs = 0;
    g_ss.inputReturned = g_ss.inputSubmitted;
    _ClearSilentStallLocked(&g_ss);
    _OnEvent(&component, &g_ss, OMX_EventError, (OMX_U32)OMX_ErrorStreamCorrupt, 0, NULL);
    assert(g_ss.bitstreamStallArmed && !g_ss.presentationHealthy);
    g_ss.inputSubmitted++;
    gpu_error = 1;
    present_and_wait(&b);
    gpu_error = 0;
    assert(!g_ss.bitstreamStallArmed && !g_ss.presentationHealthy && !g_ss.presentRecoveryPending);
    for (unsigned i = 0; i < 11; ++i)
        assert(av_sink_frame(pframe, sizeof(pframe), 1000) == 0);
    g_ss.silentStallSinceMs = _NowMs() - 5100ULL;
    assert(av_sink_frame(pframe, sizeof(pframe), 1000) < 0 && g_ss.omxError);

    /* (13) Synchronous OMX error latched during CODECCONFIG submission returns -1
     *      immediately instead of waiting for the next picture. */
    {
        const uint8_t cfg[] = {0, 0, 0, 1, 0x67, 0x11, 0, 0, 1, 0x68, 0x22};
        g_ss.omxError = 0;
        g_ss.configLen = 0;
        g_ss.fedConfig = 0;
        g_ss.needsIDR = 1;
        component.EmptyThisBuffer = submit_with_sync_omx_err;
        assert(av_sink_frame(cfg, sizeof(cfg), 1000) < 0 && g_ss.omxError);
        component.EmptyThisBuffer = submit;
    }

    /* (14) Concurrent control-thread snapshot vs _Teardown reset (TSan coverage). */
    {
        pthread_t poller;
        g_ss.omxError = 0;
        g_ss.presentationHealthy = 1;
        g_ss.silentStallSoft = 1;
        g_ss.silentStallLastPicMs = _NowMs();
        __atomic_store_n(&poll_race_stop, 0, __ATOMIC_RELEASE);
        assert(pthread_create(&poller, NULL, poll_snapshot_race_thread, NULL) == 0);
        for (unsigned iter = 0; iter < 50; ++iter) {
            pthread_mutex_lock(&g_ss.lock);
            g_ss.callbacksClosing = 0;
            g_ss.started = g_ss.running = 1;
            g_ss.presentationHealthy = 1;
            g_ss.silentStallSoft = 1;
            g_ss.silentStallLastPicMs = _NowMs();
            pthread_mutex_unlock(&g_ss.lock);
            _DrainCallbacksAndPresenter(&g_ss);
            pthread_mutex_lock(&g_ss.lock);
            _ClearSilentStallLocked(&g_ss);
            g_ss.started = 0;
            g_ss.presentationHealthy = 0;
            pthread_mutex_unlock(&g_ss.lock);
        }
        __atomic_store_n(&poll_race_stop, 1, __ATOMIC_RELEASE);
        pthread_join(poller, NULL);
    }

    _DrainCallbacksAndPresenter(&g_ss);
    g_ss = saved;
    pthread_mutex_destroy(&g_ss.lock);
    pthread_mutex_init(&g_ss.lock, NULL);
    pthread_cond_destroy(&g_ss.cond);
    _CondInit(&g_ss.cond);
}

int main(void) {
    const uint8_t config[] = {0,0,0,1,0x67,0x11,0,0,1,0x68,0x22};
    const uint8_t next_config[] = {0,0,0,1,0x67,0x33,0,0,1,0x68,0x44};
    const uint8_t idr[] = {0,0,0,1,0x65,0x55};
    const uint8_t pframe[] = {0,0,0,1,0x41,0x66};
    uint8_t mixed[sizeof(next_config) + sizeof(idr)];
    unsigned before;
    alarm(15);
    assert(setenv("ALT_FATAL_STATE", "/tmp/altscreen_sink_test_fatal.txt", 1) == 0);
    assert(setenv("ALT_FATAL_SLOG", "/tmp/altscreen_sink_test_slog.txt", 1) == 0);
    clear_fatal_state();
    callback_thread = pthread_self();
    pthread_mutex_init(&g_ss.lock, NULL);
    _CondInit(&g_ss.cond);
    _CondInit(&gpu_cond);
    component.EmptyThisBuffer = submit;
    g_ss.decoder = &component;
    g_ss.started = g_ss.running = 1;
    g_ss.inBufs = inputs;
    g_ss.nInBufs = 1;
    g_ss.freeIn = free_input;
    g_ss.freeInTail = 1;
    input.pBuffer = storage;
    input.nAllocLen = sizeof(storage);

    assert(av_sink_frame(config, sizeof(config), 1000) == 0);
    assert(submissions == 1 && submitted_len == sizeof(config));
    assert(submitted_flags & OMX_BUFFERFLAG_CODECCONFIG);
    assert(submitted_time == 0 && g_ss.newestInputMs == 0);
    assert(g_ss.needsIDR);
    assert(av_sink_frame(pframe, sizeof(pframe), 1000) < 0 && submissions == 1);
    assert(av_sink_frame(idr, sizeof(idr), 1000) == 0 && !g_ss.needsIDR);
    assert(submitted_time == 1000000 && g_ss.newestInputMs == 1000);

    /* A repeated avcC must not disturb the decoder after its first IDR. A
     * genuinely changed codec needs a fresh transport/decoder, never a live
     * CODECCONFIG submission into Qualcomm's reference chain. */
    before = submissions;
    assert(av_sink_frame(config, sizeof(config), 1000) == 0);
    assert(submissions == before && !g_ss.needsIDR);
    assert(av_sink_frame(next_config, sizeof(next_config), 1000) < 0);
    assert(submissions == before && !g_ss.needsIDR);
    /* A new generation receives the new config before its first IDR. */
    g_ss.configLen = 0; g_ss.fedConfig = 0; g_ss.needsIDR = 1;
    assert(av_sink_frame(next_config, sizeof(next_config), 1000) == 0);
    assert(submissions == before + 1 && submitted_len == sizeof(next_config));
    assert(!memcmp(submitted, next_config, sizeof(next_config)));
    assert(submitted_flags & OMX_BUFFERFLAG_CODECCONFIG);

    /* Parameter sets + picture is a complete picture, not a config-only record. */
    memcpy(mixed, next_config, sizeof(next_config));
    memcpy(mixed + sizeof(next_config), idr, sizeof(idr));
    before = submissions;
    assert(av_sink_frame(mixed, sizeof(mixed), 1000) == 0);
    assert(submissions == before + 1 && submitted_len == sizeof(mixed));
    assert(!memcmp(submitted, mixed, sizeof(mixed)));
    assert(!(submitted_flags & OMX_BUFFERFLAG_CODECCONFIG) && !g_ss.needsIDR);

    submit_error = OMX_ErrorHardware;
    before = submissions;
    assert(av_sink_frame(pframe, sizeof(pframe), 1000) < 0 && submissions == before);
    assert(g_ss.freeInTail - g_ss.freeInHead == 1); /* rejected buffer is returned */
    assert(!g_ss.coreFatal); /* an ETB ErrorHardware RETURN is not a core event */
    submit_error = OMX_ErrorNone;
    input.nAllocLen = 4;
    assert(av_sink_frame(pframe, sizeof(pframe), 1000) < 0 && submissions == before);
    assert(g_ss.freeInTail - g_ss.freeInHead == 1);

    /* EmptyDone can sit behind the first frame's healthy <750 ms loader join.
     * The old 500 ms input deadline killed this working decoder. */
    input.nAllocLen = sizeof(storage);
    g_ss.freeInHead = g_ss.freeInTail;
    pthread_t returning_input;
    assert(!pthread_create(&returning_input, NULL, delayed_empty, NULL));
    assert(av_sink_frame(pframe, sizeof(pframe), 1200) == 0);
    pthread_join(returning_input, NULL);
    assert(!g_ss.omxError && submitted_time == 1200000);
    {
        alt_frame_meta_t meta = {0};
        frame_trace_t *trace;
        meta.version = ALT_WIRE_VERSION;
        meta.generation = 7;
        meta.sequence = 123;
        meta.sender_pts = UINT64_C(0x123456789abcdef0);
        meta.received_us = alt_timing_now_us();
        assert(av_sink_frame_ex(pframe, sizeof(pframe), 1200, &meta) == 0);
        trace = _FindFrameTrace(&g_ss, submitted_time);
        assert(trace && trace->meta.generation == 7 && trace->meta.sequence == 123);
        assert(trace->meta.sender_pts == meta.sender_pts && !g_ss.incoming_meta.version);
    }
    omx_contract();
    presentation_latency();
    presentation_queue();
    presentation_faults();
    presentation_corrupt_output();
    silent_output_stall();
    fatal_hardening();

    /* State notifications without a returned buffer must not extend the input
     * deadline indefinitely. GPU ownership still has its separate watchdog. */
    g_ss.freeInHead = g_ss.freeInTail;
    uint64_t wait_begin = _NowMs();
    assert(!pthread_create(&returning_input, NULL, spurious_wakes, NULL));
    assert(av_sink_frame(pframe, sizeof(pframe), 1300) < 0 && g_ss.omxError);
    uint64_t waited = _NowMs() - wait_begin;
    assert(waited >= 2900 && waited < 3800); /* ALT_INPUT_WAIT_MS = 3000 */
    pthread_join(returning_input, NULL);

    /* Failed starts report loss of continuity and preserve the bounded retry
     * budget across transport sessions that never produced a working decoder. */
    clear_fatal_state();
    g_ss.started = g_ss.running = 0;
    g_ss.decoder = NULL;
    g_ss.inBufs = NULL; g_ss.freeIn = NULL; g_ss.nInBufs = 0;
    for (unsigned i = 0; i < 3; ++i) {
        assert(av_sink_frame(config, sizeof(config), 1000) < 0);
        av_sink_session_end();
    }
    assert(init_attempts == 3 && g_ss.startFails == 3);
    assert(av_sink_frame(config, sizeof(config), 1000) < 0 && init_attempts == 3);
    assert(!g_ss.coreFatal);
    clear_fatal_state();
    pthread_cond_destroy(&gpu_cond);
    pthread_cond_destroy(&g_ss.cond);
    pthread_mutex_destroy(&g_ss.lock);
    puts("altscreen_sink_test: config/IDR, rejection, cooldown, delayed EmptyDone, steady decoder latency, native OMX ABI, async ownership/stop/faults, core-fatal marker/backoff/degrade/one-shot-guard PASS");
    return 0;
}
