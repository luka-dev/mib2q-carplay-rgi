/* Exercise a single static OMX picture from FillDone through the real presenter.
 * Accelerate only the presenter's timed waits. The loader, join and callback
 * drain still run on real threads. A successful transition swap at t=0 has
 * zero map weight, so record the shader's reveal and direct draw separately. */
#include "altscreen_present_fixture.h"

#define MS_NS 1000000ULL
static pthread_t owner;
static int sink_clock(clockid_t id, struct timespec *ts) {
    if (pthread_equal(pthread_self(), owner)) return clock_gettime(id, ts);
    return test_clock_gettime(CLOCK_MONOTONIC, ts);
}
static int sink_wait(pthread_cond_t *cond, pthread_mutex_t *lock, const struct timespec *until) {
    if (pthread_equal(pthread_self(), owner))
        return pthread_cond_timedwait(cond, lock, until);
    uint64_t deadline = (uint64_t)until->tv_sec * 1000000000ULL + until->tv_nsec;
    assert(deadline > fake_now_ns && deadline - fake_now_ns <= 50 * MS_NS);
    fake_now_ns = deadline;
    return ETIMEDOUT;
}
#define clock_gettime sink_clock
#define pthread_cond_timedwait sink_wait
#include "../altscreen_render/sink_omx_qnx.c"
#undef pthread_cond_timedwait
#undef clock_gettime

static OMX_COMPONENTTYPE component;
static OMX_BUFFERHEADERTYPE picture, *slot = &picture;
static uint64_t first_post, first_mix, first_direct;
static unsigned recycled;

static void observe(unsigned program, float mix) {
    if (!first_post) {
        assert(!av_sink_video_ready()); /* still inside the first swap */
        first_post = fake_now_ns;
    }
    if (program != 33 && !first_direct) first_direct = fake_now_ns;
    if ((program != 33 || mix > 0) && !first_mix) first_mix = fake_now_ns;
}

static OMX_ERRORTYPE recycle(OMX_HANDLETYPE handle, OMX_BUFFERHEADERTYPE *buffer) {
    assert(handle == &component && buffer == slot);
    assert(!screen_egl_present_transition_active(&presenter));
    pthread_mutex_lock(&g_ss.lock);
    assert(!g_ss.presentOwned[0] && !recycled);
    ++recycled;
    pthread_cond_broadcast(&g_ss.cond);
    pthread_mutex_unlock(&g_ss.lock);
    return OMX_ErrorNone;
}

static int run(const char *mode, const char *legacy, unsigned ready_ms,
               unsigned wait_ms, int expect_flight) {
    assert(!(mode ? setenv("ALTSCREEN_LOADER_MODE", mode, 1) : unsetenv("ALTSCREEN_LOADER_MODE")));
    assert(!(legacy ? setenv("ALTSCREEN_LOADER_MIN_MS", legacy, 1) : unsetenv("ALTSCREEN_LOADER_MIN_MS")));
    first_post = first_mix = first_direct = 0;
    recycled = 0;
    unsigned cache_before = cache_draws;
    g_ss.callbacksClosing = g_ss.presentationHealthy = 0;
    assert(!_StartLoader(&g_ss));
    assert(av_sink_loader_ready() && !av_sink_video_ready());
    /* Pending starts after hardware settle. A second notification on source
     * attachment must not restart this interval. */
    fake_now_ns += 400 * MS_NS;
    screen_egl_present_set_stream_pending(&presenter, 1);
    fake_now_ns += (ready_ms / 2) * MS_NS;
    screen_egl_present_set_stream_pending(&presenter, 1);
    fake_now_ns += (ready_ms - ready_ms / 2) * MS_NS;
    uint64_t ready = fake_now_ns;
    g_ss.running = g_ss.started = g_ss.winReady = 1;
    assert(!_StartPresentThread(&g_ss));
    assert(_OnFillDone(&component, &g_ss, slot) == OMX_ErrorNone);
    pthread_mutex_lock(&g_ss.lock);
    while (!recycled) pthread_cond_wait(&g_ss.cond, &g_ss.lock);
    pthread_mutex_unlock(&g_ss.lock);
    assert(!av_sink_loader_ready() && av_sink_video_ready() == !fail_post);
    _DrainCallbacksAndPresenter(&g_ss);
    assert(!av_sink_video_ready() && recycled == 1);
    screen_egl_present_set_stream_pending(&presenter, 0);
    if (fail_post) {
        assert(!first_post && !first_mix && !first_direct);
        puts("failed video swap: no video readiness PASS");
        return 1;
    }
    assert(first_post >= ready && first_mix >= first_post && first_direct >= first_mix);
    int ok = first_post - ready == wait_ms * MS_NS &&
             cache_draws - cache_before == (unsigned)expect_flight &&
             (expect_flight ? (first_mix > first_post && first_mix < first_direct &&
                               first_direct - first_post >= 700 * MS_NS &&
                               first_direct - first_post < 733 * MS_NS)
                            : first_post == first_direct);
    printf("mode=%s legacy=%s ready_ms=%u wait_ms=%llu reveal_ms=%llu direct_ms=%llu "
           "expected_wait_ms=%u flight=%d %s\n", mode ? mode : "-", legacy ? legacy : "-",
           ready_ms, (first_post - ready) / MS_NS, (first_mix - ready) / MS_NS,
           (first_direct - ready) / MS_NS, wait_ms, expect_flight, ok ? "PASS" : "FAIL");
    return ok;
}

/* A static map may never supply another FillDone. A failed first swap must
 * leave readiness off until the next successful draw of the same OMX slot. */
static int retry_static_picture(const char *mode) {
    assert(!setenv("ALTSCREEN_LOADER_MODE", mode, 1));
    assert(!unsetenv("ALTSCREEN_LOADER_MIN_MS"));
    assert(presenter.transition_program && !fail_post);
    first_post = first_mix = first_direct = 0;
    recycled = 0;
    unsigned before = finishes;
    fail_video_swaps = 1;
    g_ss.callbacksClosing = g_ss.presentationHealthy = 0;
    assert(!_StartLoader(&g_ss));
    assert(av_sink_loader_ready() && !av_sink_video_ready());
    screen_egl_present_set_stream_pending(&presenter, 1);
    fake_now_ns += 1500 * MS_NS; /* no remaining hold in either mode */
    uint64_t ready = fake_now_ns;
    g_ss.running = g_ss.started = g_ss.winReady = 1;
    assert(!_StartPresentThread(&g_ss));
    assert(_OnFillDone(&component, &g_ss, slot) == OMX_ErrorNone);
    pthread_mutex_lock(&g_ss.lock);
    while (!recycled) pthread_cond_wait(&g_ss.cond, &g_ss.lock);
    pthread_mutex_unlock(&g_ss.lock);
    int video_ready = av_sink_video_ready();
    assert(!av_sink_loader_ready() && !fail_video_swaps);
    _DrainCallbacksAndPresenter(&g_ss);
    screen_egl_present_set_stream_pending(&presenter, 0);
    assert(!av_sink_video_ready() && recycled == 1);
    int ok = video_ready && first_post == ready + 33 * MS_NS && first_direct &&
             (strcmp(mode, "instant") || (first_post == first_direct && finishes - before == 2));
    printf("mode=%s single FillDone transient swap failure: draws=%u video_ready=%d "
           "recycled=%u first_post_ms=%ld %s\n", mode, finishes - before, video_ready,
           recycled, first_post ? (long)((first_post - ready) / MS_NS) : -1L, ok ? "PASS" : "FAIL");
    return ok;
}

int main(void) {
    alarm(15);
    owner = pthread_self();
    assert(!setenv("ALT_FATAL_STATE", "/dev/null", 1));
    GLuint texture = 77;
    EGLImageKHR image = (void *)3;
    presenter.width = 1440;
    presenter.height = 542;
    presenter.src_width = 1440;
    presenter.src_height = 542;
    presenter.program = 22;
    presenter.loader_program = 11;
    presenter.logo_texture = 7;
    presenter.sig_texture = 8;
    presenter.transition_program = 33;
    presenter.transition_fbo = 44;
    presenter.transition_mix = 5;
    presenter.source_count = 1;
    presenter.textures = &texture;
    presenter.images = &image;
    presenter.image_target_texture = refresh;
    pthread_mutex_init(&presenter.gl_lock, NULL);
    presenter.gl_lock_initialized = 1;
    pthread_mutex_init(&g_ss.lock, NULL);
    _CondInit(&g_ss.cond);
    component.FillThisBuffer = recycle;
    picture.nFilledLen = 1024;
    g_ss.present = &presenter;
    g_ss.decoder = &component;
    g_ss.nOutBufs = 1;
    g_ss.outBufs = &slot;
    g_ss.mailbox = 1;
    on_post = observe;
    fake_now_ns = 10000 * MS_NS;

    int ok = run(NULL, NULL, 200, 800, 1);
    ok &= run("standard", NULL, 999, 1, 1);
    ok &= run("standard", NULL, 1000, 0, 1);
    ok &= run("unknown", NULL, 200, 800, 1);
    ok &= run("", NULL, 200, 800, 1);
    ok &= run(NULL, "250", 200, 50, 1);
    ok &= run(NULL, "0", 200, 0, 1);
    const char *modes[] = {"standard", "fast", "instant"};
    for (unsigned i = 0; i < 3; ++i) {
        ok &= run(modes[i], NULL, 200, i == 0 ? 800 : 0, i != 2);
        ok &= run(modes[i], NULL, 1500, 0, i != 2);
    }
    /* A cancelled session can still have an unexpired hold. Reuse the
     * presenter: the next session must not inherit that old deadline. */
    assert(!setenv("ALTSCREEN_LOADER_MODE", "standard", 1));
    g_ss.callbacksClosing = g_ss.presentationHealthy = 0;
    assert(!_StartLoader(&g_ss));
    screen_egl_present_set_stream_pending(&presenter, 1);
    assert(screen_egl_present_loader_hold_remaining_ms(&presenter) == 1000);
    screen_egl_present_stop_loader(&presenter);
    screen_egl_present_set_stream_pending(&presenter, 0);
    ok &= run("instant", NULL, 100, 0, 0);
    ok &= retry_static_picture("standard");
    ok &= retry_static_picture("instant");
    presenter.transition_program = 0; /* unavailable shader */
    ok &= run("standard", NULL, 200, 800, 0);
    fail_post = 1;
    unsigned before = finishes;
    ok &= run("instant", NULL, 200, 0, 0);
    printf("mode=instant persistent swap failure: draws=%u recycled=%u\n", finishes - before, recycled);
    ok &= finishes - before == 2; /* a single retry, even if the second swap fails */
    fail_loader_post = 1;
    g_ss.callbacksClosing = 0;
    assert(_StartLoader(&g_ss) < 0 && !av_sink_loader_ready() && !av_sink_video_ready());
    puts("failed synchronous loader swap: no readiness PASS");
    assert(finishes == refreshes);
    pthread_cond_destroy(&g_ss.cond);
    pthread_mutex_destroy(&g_ss.lock);
    pthread_mutex_destroy(&presenter.gl_lock);
    return !ok;
}
