/* Real renderer queue: a failed OMX submission must end the TCP generation
 * and discard queued dependants, while stale failures cannot kill a replug. */
#include <assert.h>
#include <poll.h>
#include <pthread.h>
#include <time.h>

/* Control elapsed time and the worker's wake-up separately. In particular,
 * the reader may receive a whole burst before the idle worker gets CPU. */
static unsigned clock_ms = 1000;
static int worker_clock(clockid_t id, struct timespec *ts) {
    if (id != CLOCK_MONOTONIC) return clock_gettime(id, ts);
    unsigned ms = __atomic_load_n(&clock_ms, __ATOMIC_RELAXED);
    ts->tv_sec = ms / 1000;
    ts->tv_nsec = (ms % 1000) * 1000000L;
    return 0;
}

static pthread_cond_t idle_cond = PTHREAD_COND_INITIALIZER;
static int idle, park; /* both protected by g_decode_lock */
static int worker_wait(pthread_cond_t *cond, pthread_mutex_t *lock) {
    idle = 1;
    pthread_cond_signal(&idle_cond);
    do {
        assert(!pthread_cond_wait(cond, lock));
    } while (park);
    idle = 0;
    return 0;
}
#define clock_gettime worker_clock
#define pthread_cond_wait worker_wait
#define main renderer_program_main
#include "../altscreen_render/main.c"
#undef main
#undef pthread_cond_wait
#undef clock_gettime

static int last_fatal_code, deaths;
static char last_fatal_reason[96];

static pthread_mutex_t test_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t test_cond = PTHREAD_COND_INITIALIZER;
static int sink_block = 1, sink_release, sink_error = -1;
static unsigned sink_calls, last_byte;

int av_sink_open(void) { return 0; }
int av_sink_frame(const uint8_t *bytes, uint32_t len, uint64_t received_ms) {
    int result;
    assert(len == 1);
    assert(received_ms > 0 && received_ms <= decode_now_ms());
    pthread_mutex_lock(&test_lock);
    ++sink_calls;
    last_byte = bytes[0];
    pthread_cond_broadcast(&test_cond);
    while (sink_block && !sink_release) pthread_cond_wait(&test_cond, &test_lock);
    result = sink_error;
    sink_error = 0;
    pthread_mutex_unlock(&test_lock);
    return result;
}
int av_sink_frame_ex(const uint8_t *b, uint32_t n, uint64_t stamp, const alt_frame_meta_t *meta) {
    (void)meta;
    return av_sink_frame(b, n, stamp);
}
static int hold_end, entered_end;
void av_sink_session_end(void) {
    pthread_mutex_lock(&test_lock);
    entered_end = 1;
    pthread_cond_broadcast(&test_cond);
    while (hold_end) pthread_cond_wait(&test_cond, &test_lock);
    pthread_mutex_unlock(&test_lock);
}
int av_sink_loader_ready(void) { return 0; }
int av_sink_output_stalled(void) { return 0; }
int av_sink_video_ready(void) { return 1; }
void av_sink_present_snapshot(int *v, int *l, int *s) {
    if (v) *v = 1;
    if (l) *l = 0;
    if (s) *s = 0;
}
const char *av_sink_omx_stage(void) { return 0; }
void av_sink_fatal_exit(int code, const char *reason) {
    /* test seam: remember the last watchdog death instead of exiting */
    ++deaths;
    last_fatal_code = code;
    snprintf(last_fatal_reason, sizeof(last_fatal_reason), "%s", reason);
}
void av_sink_close(void) { }
void av_sink_set_layout(int m, int s, int raw) { (void)m; (void)s; (void)raw; }
void altctl_start(int (*video_ready)(void)) { (void)video_ready; }
void altctl_stop(void) { }

static void wait_for_calls(unsigned count) {
    pthread_mutex_lock(&test_lock);
    while (sink_calls < count) pthread_cond_wait(&test_cond, &test_lock);
    pthread_mutex_unlock(&test_lock);
}

static int expect_watchdog(const char *scenario, int expected) {
    int ok = deaths == expected && (!deaths || (last_fatal_code == 90 &&
                                                 !strcmp(last_fatal_reason, "worker_stuck")));
    fprintf(stderr, "%s: exits=%d code=%d reason=%s expected_exits=%d %s\n", scenario, deaths,
            deaths ? last_fatal_code : 0, deaths ? last_fatal_reason : "-", expected,
            ok ? "PASS" : "FAIL");
    deaths = 0;
    return ok;
}

static unsigned pause_stream(unsigned ms, int hold) {
    pthread_mutex_lock(&g_decode_lock);
    while (!idle || g_decode_head) pthread_cond_wait(&idle_cond, &g_decode_lock);
    assert(!g_decode_items && !g_decode_worker_busy);
    park = hold;
    __atomic_fetch_add(&clock_ms, ms, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&g_decode_lock);
    return sink_calls;
}

static void drain_burst(unsigned before) {
    pthread_mutex_lock(&g_decode_lock);
    assert(g_decode_items == 3 && !g_decode_worker_busy);
    park = 0;
    pthread_cond_signal(&g_decode_cond);
    pthread_mutex_unlock(&g_decode_lock);
    wait_for_calls(before + 3);
}

static int resume_burst(uint32_t gen, unsigned ms) {
    uint8_t frame = 4;
    unsigned before = pause_stream(ms, 1);
    for (unsigned i = 0; i < 3; ++i) assert(!decode_queue_frame(gen, &frame, 1));
    drain_burst(before);
    return expect_watchdog(ms == 20000 ? "idle 20000 ms, burst" : "idle 20001 ms, burst", 0);
}

/* Dropping a compressed backlog at an IDR must not count as worker progress. */
static int replace_backlog(uint32_t gen, int busy) {
    uint8_t frame = 7;
    alt_frame_meta_t idr = {0};
    idr.version = ALT_WIRE_VERSION;
    idr.flags = ALT_WIRE_IDR;
    assert(!decode_queue_frame_ex(gen, &frame, 1, &idr, NULL, NULL));
    pthread_mutex_lock(&g_decode_lock);
    assert(g_decode_items == 1 && g_decode_worker_busy == busy);
    assert(g_decode_head->meta.flags & ALT_WIRE_IDR);
    pthread_mutex_unlock(&g_decode_lock);
    assert(!decode_queue_frame(gen, &frame, 1));
    assert(!decode_queue_frame(gen, &frame, 1));
    return expect_watchdog(busy ? "busy 20001 ms, IDR" : "queued 20001 ms, IDR", 1);
}

static int watchdog_on_resume(uint32_t gen) {
    uint8_t frame = 5, fresh = 6;
    int pair[2];
    int ok = resume_burst(gen, 20000);
    ok &= resume_burst(gen, 20001);

    unsigned before = pause_stream(0, 1);
    assert(decode_presentation_state() == ALT_PRESENT_VIDEO && g_decode_steady);
    assert(!decode_queue_frame(gen, &frame, 1));
    assert(!decode_queue_frame(gen, &frame, 1));
    __atomic_fetch_add(&clock_ms, 20001, __ATOMIC_RELAXED);
    ok &= replace_backlog(gen, 0);
    drain_burst(before);

    /* A longer legal pause. This time the worker takes the first picture
     * immediately, then hangs in the sink with nothing else queued yet. */
    before = pause_stream(60000, 0);
    pthread_mutex_lock(&test_lock);
    sink_release = 0;
    pthread_mutex_unlock(&test_lock);
    assert(!decode_queue_frame(gen, &frame, 1));
    wait_for_calls(before + 1);
    /* An empty queue alone is not idle when the sink is still busy. */
    __atomic_fetch_add(&clock_ms, 1000, __ATOMIC_RELAXED);
    for (unsigned i = 0; i < 3; ++i) assert(!decode_queue_frame(gen, &frame, 1));
    ok &= expect_watchdog("idle 60000 ms, first frame in flight", 0);
    __atomic_fetch_add(&clock_ms, 19000, __ATOMIC_RELAXED);
    assert(!decode_queue_frame(gen, &frame, 1));
    ok &= expect_watchdog("busy 20000 ms", 0);
    __atomic_fetch_add(&clock_ms, 1, __ATOMIC_RELAXED);
    ok &= replace_backlog(gen, 1);

    /* The test can continue past a recorded fatal call. A new owner
     * must not buy another 20 s for a stuck old-generation callback. */
    decode_queue_end(gen);
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    uint32_t next = decode_queue_begin(pair[0]);
    assert(next && next != gen);
    assert(!decode_queue_frame(next, &fresh, 1)); /* BEGIN + 1 */
    ok &= expect_watchdog("busy across reconnect, two pending", 0);
    assert(!decode_queue_frame(next, &fresh, 1));
    ok &= expect_watchdog("busy across reconnect, three pending", 1);
    pthread_mutex_lock(&test_lock);
    sink_release = 1;
    pthread_cond_broadcast(&test_cond);
    pthread_mutex_unlock(&test_lock);
    wait_for_calls(before + 3);
    assert(pause_stream(60000, 0) == before + 3 && last_byte == fresh);
    pthread_mutex_lock(&test_lock);
    hold_end = 1;
    entered_end = 0;
    pthread_mutex_unlock(&test_lock);
    decode_queue_end(next);
    pthread_mutex_lock(&test_lock);
    while (!entered_end) pthread_cond_wait(&test_cond, &test_lock);
    pthread_mutex_unlock(&test_lock);
    /* A fresh BEGIN may race an old END after an idle disconnect. */
    gen = decode_queue_begin(pair[0]);
    assert(gen && gen != next);
    for (unsigned i = 0; i < 2; ++i) assert(!decode_queue_frame(gen, &fresh, 1));
    ok &= expect_watchdog("idle 60000 ms, END across reconnect", 0);
    __atomic_fetch_add(&clock_ms, 20000, __ATOMIC_RELAXED);
    assert(!decode_queue_frame(gen, &fresh, 1));
    ok &= expect_watchdog("busy END 20000 ms", 0);
    __atomic_fetch_add(&clock_ms, 1, __ATOMIC_RELAXED);
    assert(!decode_queue_frame(gen, &fresh, 1));
    ok &= expect_watchdog("busy END 20001 ms", 1);
    pthread_mutex_lock(&test_lock);
    hold_end = 0;
    pthread_cond_broadcast(&test_cond);
    pthread_mutex_unlock(&test_lock);
    wait_for_calls(before + 7);
    decode_queue_end(gen);
    close(pair[0]); close(pair[1]);
    assert(pause_stream(0, 0) == before + 7 && last_byte == fresh);
    return ok;
}

int main(void) {
    int pair[2], replacement[2];
    uint32_t generation, next;
    uint8_t first = 1, dependent = 2, fresh = 3, byte;
    struct pollfd p;
    alarm(15);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    assert(decode_worker_start() == 0);
    generation = decode_queue_begin(pair[0]);
    assert(generation);
    assert(decode_queue_frame(generation, &first, 1) == 0);
    wait_for_calls(1);
    assert(decode_queue_frame(generation, &dependent, 1) == 0);
    assert(decode_queue_frame(generation, &dependent, 1) == 0);
    pthread_mutex_lock(&test_lock);
    sink_release = 1;
    pthread_cond_broadcast(&test_cond);
    pthread_mutex_unlock(&test_lock);
    p.fd = pair[1]; p.events = POLLIN; p.revents = 0;
    assert(poll(&p, 1, 2000) == 1);
    assert(read(pair[1], &byte, 1) == 0); /* peer sees EOF, can recover with config + IDR */
    assert(decode_queue_frame(generation, &dependent, 1) == -1);
    decode_queue_end(generation);
    close(pair[0]); close(pair[1]);

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, replacement) == 0);
    next = decode_queue_begin(replacement[0]);
    assert(next && next != generation);
    decode_queue_fail(generation); /* delayed old-generation failure */
    assert(write(replacement[0], &fresh, 1) == 1);
    assert(read(replacement[1], &byte, 1) == 1 && byte == fresh);
    assert(decode_queue_frame(next, &fresh, 1) == 0);
    wait_for_calls(2);
    assert(pause_stream(0, 0) == 2 && last_byte == fresh); /* no stale dependent pictures */
    int watchdog_ok = watchdog_on_resume(next);
    close(replacement[0]); close(replacement[1]);
    decode_worker_stop();
    assert(!deaths);
    /* Stopped-worker check: idle burst >20 s does not fire fatal 90; stuck busy worker does. */
    {
        int idle_pair[2];
        uint32_t idle_gen;
        g_decode_stop = 0;
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, idle_pair) == 0);
        idle_gen = decode_queue_begin(idle_pair[0]);
        assert(idle_gen);
        pthread_mutex_lock(&g_decode_lock);
        g_decode_worker_busy = 0;
        decode_queue_clear_locked();
        g_decode_last_progress_ms = decode_now_ms() > 25000ULL ? decode_now_ms() - 25000ULL : 1ULL;
        pthread_mutex_unlock(&g_decode_lock);
        deaths = 0;
        last_fatal_code = 0;
        last_fatal_reason[0] = '\0';
        assert(decode_queue_frame(idle_gen, &fresh, 1) == 0);
        assert(decode_queue_frame(idle_gen, &fresh, 1) == 0);
        assert(decode_queue_frame(idle_gen, &fresh, 1) == 0);
        assert(deaths == 0 && last_fatal_code == 0);
        pthread_mutex_lock(&g_decode_lock);
        g_decode_worker_busy = 1;
        g_decode_last_progress_ms = decode_now_ms() > 25000ULL ? decode_now_ms() - 25000ULL : 1ULL;
        pthread_mutex_unlock(&g_decode_lock);
        assert(decode_queue_frame(idle_gen, &fresh, 1) == 0);
        assert(deaths == 1 && last_fatal_code == 90);
        deaths = 0;
        pthread_mutex_lock(&g_decode_lock);
        g_decode_worker_busy = 0;
        decode_queue_clear_locked();
        decode_pool_clear_locked();
        pthread_mutex_unlock(&g_decode_lock);
        close(idle_pair[0]); close(idle_pair[1]);
    }
    alarm(0);
    if (!watchdog_ok) return 1;
    puts("altscreen_worker_test: failure + EOF, replug, idle bursts and busy watchdog PASS");
    return 0;
}
