/*
 * Host ASan/UBSan test for the AirPlayReceiverSessionTearDown per-session fence
 * in hook/framework/airplay_seams.c (#215 / CN K1004 AirTunesClock double-free).
 *
 * Exercises the exact production airplay_seams.c with deterministic mock
 * dlsym/CFLite leaves: concurrent full teardown, selective-vs-full overlap &
 * drain, unknown CFLite classification, pthread_cancel waiter safety, failed
 * SETUP -> same-session SETUP retry lifecycle, re-entrancy, recycled pointer,
 * and >16-slot eviction.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define ENABLE_LOGGING 0
#define ENABLE_STATE_TRACE 0

static void *test_dlsym(void *handle, const char *symbol);
#define dlsym test_dlsym

#include "../hook/framework/airplay_seams.c"

#undef dlsym

static int g_mod_on_td_calls;
static int g_mod_on_td_final_calls;

static void stub_on_td(void *session, void *request, int32_t reason)
{
    (void)session; (void)request; (void)reason;
    __sync_add_and_fetch(&g_mod_on_td_calls, 1);
}

static void stub_on_td_final(void *session, void *request, int32_t reason)
{
    (void)session; (void)request; (void)reason;
    __sync_add_and_fetch(&g_mod_on_td_final_calls, 1);
}

static const hook_module_def_t g_test_module = {
    .name = "test_td_mod",
    .priority = 10,
    .airplay = {
        .on_teardown = stub_on_td,
        .on_teardown_final = stub_on_td_final,
    },
};

hook_result_t hook_framework_init(void) { return HOOK_OK; }
void hook_note_ncm_carrier(const char *tag) { (void)tag; }
size_t hook_framework_module_count(void) { return 1; }
const hook_module_def_t *hook_framework_module_at(size_t index)
{
    return index == 0 ? &g_test_module : NULL;
}

/* Mock CFLite leaves for seam_teardown_classify. */
static int g_req_nonempty_marker;
static int g_req_empty_marker;
static int g_streams_nonempty;
static int g_streams_empty;
static int g_key_marker;
static int g_fail_cf_str;

static void *fake_cf_str(void *alloc, const char *s, unsigned enc)
{
    (void)alloc; (void)s; (void)enc;
    return g_fail_cf_str ? NULL : &g_key_marker;
}
static void *fake_cf_typed_get(const void *dict, const void *key, uint32_t tid, int32_t *err)
{
    (void)key; (void)tid; (void)err;
    if (dict == &g_req_nonempty_marker) return &g_streams_nonempty;
    if (dict == &g_req_empty_marker) return &g_streams_empty;
    return NULL;
}
static uint32_t fake_cf_arr_type(void) { return 42u; }
static int fake_cf_arr_count(const void *arr) { return arr == &g_streams_nonempty ? 1 : 0; }
static void fake_cf_release(const void *cf) { (void)cf; }

typedef struct {
    void *clock_obj;
} fake_session_t;

static pthread_mutex_t g_stock_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_stock_cond = PTHREAD_COND_INITIALIZER;
static int g_real_td_full_calls;
static int g_real_td_stream_calls;
static int g_hold_in_real_td;
static int g_entered_real_td;
static int g_hold_in_stream_td;
static int g_entered_stream_td;
static int g_stream_td_exited;
static int g_full_saw_stream_still_active;
static int g_reenter_once;
static int g_second_caller_done;
static int g_hold_in_setup;
static int g_entered_setup;
static int g_setup_mode; /* 0 = fail (-1), 1 = fail + internal full TD, 2 = succeed + alloc clock, 3 = alloc + internal full TD + fail */
static fake_session_t *g_next_create_session;

static int fake_real_create(void **outSession, const void *inParams)
{
    (void)inParams;
    if (!outSession || !g_next_create_session) return -1;
    *outSession = g_next_create_session;
    return 0;
}

static void *fake_real_copy_info(void *s, void *q, void *m, void *e)
{
    (void)s; (void)q; (void)m; (void)e;
    return (void *)0x1;
}

static int fake_real_setup(void *s, void *r, void **out)
{
    fake_session_t *fs = (fake_session_t *)s;
    (void)r;
    if (out) *out = NULL;
    pthread_mutex_lock(&g_stock_lock);
    g_entered_setup = 1;
    pthread_cond_broadcast(&g_stock_cond);
    while (g_hold_in_setup) {
        pthread_cleanup_push(seam_unlock_td_mutex, &g_stock_lock);
        pthread_cond_wait(&g_stock_cond, &g_stock_lock);
        pthread_cleanup_pop(0);
    }
    pthread_mutex_unlock(&g_stock_lock);

    if (g_setup_mode == 1) {
        uint8_t d = 0;
        AirPlayReceiverSessionTearDown(s, NULL, -6705, &d);
        return -6705;
    }
    if (g_setup_mode == 2) {
        if (!fs->clock_obj) fs->clock_obj = malloc(64);
        assert(fs->clock_obj != NULL);
        return 0;
    }
    if (g_setup_mode == 3) {
        uint8_t d = 0;
        if (!fs->clock_obj) fs->clock_obj = malloc(64);
        assert(fs->clock_obj != NULL);
        AirPlayReceiverSessionTearDown(s, NULL, -6705, &d);
        return -6705;
    }
    return -6700;
}

static int fake_real_control(void *s, uint32_t f, const void *c, const void *q,
                             const void *p, void **out)
{
    (void)s; (void)f; (void)c; (void)q; (void)p;
    if (out) *out = NULL;
    return 0;
}

static void fake_real_teardown(void *session, void *request, int32_t reason, uint8_t *outDone)
{
    fake_session_t *s = (fake_session_t *)session;
    int full = (request == NULL || request == &g_req_empty_marker);
    (void)reason;

    if (!full) {
        __sync_add_and_fetch(&g_real_td_stream_calls, 1);
        pthread_mutex_lock(&g_stock_lock);
        g_entered_stream_td = 1;
        pthread_cond_broadcast(&g_stock_cond);
        while (g_hold_in_stream_td) {
            pthread_cond_wait(&g_stock_cond, &g_stock_lock);
        }
        g_stream_td_exited = 1;
        pthread_cond_broadcast(&g_stock_cond);
        pthread_mutex_unlock(&g_stock_lock);
        if (outDone) *outDone = 0u;
        return;
    }

    pthread_mutex_lock(&g_stock_lock);
    if (g_hold_in_stream_td) g_full_saw_stream_still_active = 1;
    pthread_mutex_unlock(&g_stock_lock);

    __sync_add_and_fetch(&g_real_td_full_calls, 1);
    void *clk = s->clock_obj;

    if (g_reenter_once) {
        uint8_t re_done = 0;
        g_reenter_once = 0;
        AirPlayReceiverSessionTearDown(session, NULL, -6705, &re_done);
        assert(re_done == 1u);
    }

    pthread_mutex_lock(&g_stock_lock);
    g_entered_real_td = 1;
    pthread_cond_broadcast(&g_stock_cond);
    while (g_hold_in_real_td) {
        pthread_cond_wait(&g_stock_cond, &g_stock_lock);
    }
    pthread_mutex_unlock(&g_stock_lock);

    if (clk) {
        free(clk);
        s->clock_obj = NULL;
    }
    if (outDone) *outDone = 1u;
}

static void *test_dlsym(void *handle, const char *symbol)
{
    (void)handle;
    if (!strcmp(symbol, "AirPlayReceiverSessionCreate")) return (void *)fake_real_create;
    if (!strcmp(symbol, "AirPlayCopyServerInfo")) return (void *)fake_real_copy_info;
    if (!strcmp(symbol, "AirPlayReceiverSessionSetup")) return (void *)fake_real_setup;
    if (!strcmp(symbol, "AirPlayReceiverSessionTearDown")) return (void *)fake_real_teardown;
    if (!strcmp(symbol, "AirPlayReceiverSessionControl")) return (void *)fake_real_control;
    if (!strcmp(symbol, "CFStringCreateWithCString")) return (void *)fake_cf_str;
    if (!strcmp(symbol, "CFDictionaryGetTypedValue")) return (void *)fake_cf_typed_get;
    if (!strcmp(symbol, "CFArrayGetTypeID")) return (void *)fake_cf_arr_type;
    if (!strcmp(symbol, "CFArrayGetCount")) return (void *)fake_cf_arr_count;
    if (!strcmp(symbol, "CFRelease")) return (void *)fake_cf_release;
    return NULL;
}

typedef struct {
    void *session;
    void *request;
    uint8_t done;
} td_arg_t;

static void *run_teardown_thread(void *arg)
{
    td_arg_t *w = (td_arg_t *)arg;
    AirPlayReceiverSessionTearDown(w->session, w->request, -6705, &w->done);
    pthread_mutex_lock(&g_stock_lock);
    g_second_caller_done++;
    pthread_cond_broadcast(&g_stock_cond);
    pthread_mutex_unlock(&g_stock_lock);
    return NULL;
}

static void *first_teardown_thread(void *arg)
{
    td_arg_t *w = (td_arg_t *)arg;
    AirPlayReceiverSessionTearDown(w->session, w->request, -6705, &w->done);
    return NULL;
}

static void *run_setup_thread(void *arg)
{
    (void)AirPlayReceiverSessionSetup(arg, NULL, NULL);
    return NULL;
}

int main(void)
{
    fake_session_t sess = {0};
    void *created = NULL;
    uint8_t done = 0;

    /* 1. Repeated selective teardowns while live run normally without poisoning full teardown. */
    sess.clock_obj = malloc(64);
    assert(sess.clock_obj != NULL);
    g_next_create_session = &sess;
    assert(AirPlayReceiverSessionCreate(&created, NULL) == 0 && created == &sess);

    done = 99;
    AirPlayReceiverSessionTearDown(&sess, &g_req_nonempty_marker, 0, &done);
    assert(done == 0u && g_real_td_stream_calls == 1 && g_real_td_full_calls == 0);
    AirPlayReceiverSessionTearDown(&sess, &g_req_nonempty_marker, 0, &done);
    assert(done == 0u && g_real_td_stream_calls == 2 && g_real_td_full_calls == 0);

    /* 2. Concurrent full + selective teardown race (#215 + P2 #4):
     * Both concurrent full and concurrent selective callers wait for full teardown,
     * neither enters stock, and both get done=1 with zero double-free. */
    g_mod_on_td_calls = 0;
    g_mod_on_td_final_calls = 0;
    g_hold_in_real_td = 1;
    g_entered_real_td = 0;
    g_second_caller_done = 0;

    td_arg_t argA = { &sess, NULL, 0 };
    td_arg_t argB = { &sess, NULL, 0 };
    td_arg_t argSel = { &sess, &g_req_nonempty_marker, 0 };
    pthread_t thA, thB, thSel;
    assert(pthread_create(&thA, NULL, first_teardown_thread, &argA) == 0);

    pthread_mutex_lock(&g_stock_lock);
    while (!g_entered_real_td) {
        pthread_cond_wait(&g_stock_cond, &g_stock_lock);
    }
    pthread_mutex_unlock(&g_stock_lock);

    assert(pthread_create(&thB, NULL, run_teardown_thread, &argB) == 0);
    assert(pthread_create(&thSel, NULL, run_teardown_thread, &argSel) == 0);
    usleep(30000);

    pthread_mutex_lock(&g_stock_lock);
    assert(g_second_caller_done == 0);
    assert(g_real_td_full_calls == 1);
    assert(g_real_td_stream_calls == 2);
    g_hold_in_real_td = 0;
    pthread_cond_broadcast(&g_stock_cond);
    pthread_mutex_unlock(&g_stock_lock);

    assert(pthread_join(thA, NULL) == 0);
    assert(pthread_join(thB, NULL) == 0);
    assert(pthread_join(thSel, NULL) == 0);
    assert(argA.done == 1u && argB.done == 1u && argSel.done == 1u);
    assert(g_real_td_full_calls == 1 && g_real_td_stream_calls == 2);
    assert(g_mod_on_td_calls == 1 && g_mod_on_td_final_calls == 1);
    assert(sess.clock_obj == NULL);

    /* 3. Late /info, /command, failed SETUP, post-DONE selective, and unknown CFLite
     * classification must ALL keep DONE and suppress teardown. */
    g_setup_mode = 0; /* fail */
    (void)AirPlayCopyServerInfo(&sess, NULL, NULL, NULL);
    assert(AirPlayReceiverSessionSetup(&sess, NULL, NULL) != 0);
    (void)AirPlayReceiverSessionControl(&sess, 0, NULL, NULL, NULL, NULL);

    done = 0;
    AirPlayReceiverSessionTearDown(&sess, &g_req_empty_marker, -6705, &done);
    assert(done == 1u && g_real_td_full_calls == 1);
    done = 0;
    AirPlayReceiverSessionTearDown(&sess, &g_req_nonempty_marker, -6705, &done);
    assert(done == 1u && g_real_td_stream_calls == 2);
    g_fail_cf_str = 1;
    done = 0;
    AirPlayReceiverSessionTearDown(&sess, &g_req_nonempty_marker, -6705, &done);
    assert(done == 1u && g_real_td_stream_calls == 2 && g_real_td_full_calls == 1);
    g_fail_cf_str = 0;

    /* 4. P1 #1: Failed SETUP runs internal full teardown (-> DONE), then a
     * legitimate SETUP retry on the same session succeeds (rc==0) and installs
     * a new clock; the next full teardown MUST run and free it once. */
    fake_session_t retry_sess = {0};
    retry_sess.clock_obj = malloc(64);
    g_next_create_session = &retry_sess;
    assert(AirPlayReceiverSessionCreate(&created, NULL) == 0 && created == &retry_sess);
    int full_before = g_real_td_full_calls;
    g_setup_mode = 1; /* fail + internal full TD */
    assert(AirPlayReceiverSessionSetup(&retry_sess, NULL, NULL) != 0);
    assert(g_real_td_full_calls == full_before + 1);
    assert(retry_sess.clock_obj == NULL);

    /* Retry SETUP succeeds on same session pointer without Create. */
    g_setup_mode = 2;
    assert(AirPlayReceiverSessionSetup(&retry_sess, NULL, NULL) == 0);
    assert(retry_sess.clock_obj != NULL);

    done = 0;
    AirPlayReceiverSessionTearDown(&retry_sess, NULL, -6705, &done);
    assert(done == 1u);
    assert(g_real_td_full_calls == full_before + 2);
    assert(retry_sess.clock_obj == NULL);
    /* Duplicate after retry teardown is still suppressed. */
    done = 0;
    AirPlayReceiverSessionTearDown(&retry_sess, NULL, -6705, &done);
    assert(done == 1u && g_real_td_full_calls == full_before + 2);

    /* 5. P2 #4 drain: Full teardown arriving while selective teardown is in flight
     * must wait for selective teardown to finish before entering stock full teardown. */
    fake_session_t drain_sess = {0};
    drain_sess.clock_obj = malloc(64);
    g_next_create_session = &drain_sess;
    assert(AirPlayReceiverSessionCreate(&created, NULL) == 0);
    g_hold_in_stream_td = 1;
    g_entered_stream_td = 0;
    g_stream_td_exited = 0;
    g_full_saw_stream_still_active = 0;
    td_arg_t argSt = { &drain_sess, &g_req_nonempty_marker, 0 };
    td_arg_t argFu = { &drain_sess, NULL, 0 };
    pthread_t thSt, thFu;
    assert(pthread_create(&thSt, NULL, first_teardown_thread, &argSt) == 0);
    pthread_mutex_lock(&g_stock_lock);
    while (!g_entered_stream_td) pthread_cond_wait(&g_stock_cond, &g_stock_lock);
    pthread_mutex_unlock(&g_stock_lock);

    full_before = g_real_td_full_calls;
    assert(pthread_create(&thFu, NULL, first_teardown_thread, &argFu) == 0);
    usleep(30000);
    assert(g_real_td_full_calls == full_before); /* full must still be draining selective */

    pthread_mutex_lock(&g_stock_lock);
    g_hold_in_stream_td = 0;
    pthread_cond_broadcast(&g_stock_cond);
    pthread_mutex_unlock(&g_stock_lock);

    assert(pthread_join(thSt, NULL) == 0);
    assert(pthread_join(thFu, NULL) == 0);
    assert(g_stream_td_exited == 1);
    assert(g_full_saw_stream_still_active == 0);
    assert(g_real_td_full_calls == full_before + 1);
    assert(drain_sess.clock_obj == NULL);

    /* 6. P2 #5: Cancelling a blocked waiter must unlock g_seam_td_lock cleanly. */
    fake_session_t cancel_sess = {0};
    cancel_sess.clock_obj = malloc(64);
    g_next_create_session = &cancel_sess;
    assert(AirPlayReceiverSessionCreate(&created, NULL) == 0);
    g_hold_in_real_td = 1;
    g_entered_real_td = 0;
    td_arg_t argOwn = { &cancel_sess, NULL, 0 };
    td_arg_t argWait = { &cancel_sess, NULL, 0 };
    pthread_t thOwn, thWait;
    assert(pthread_create(&thOwn, NULL, first_teardown_thread, &argOwn) == 0);
    pthread_mutex_lock(&g_stock_lock);
    while (!g_entered_real_td) pthread_cond_wait(&g_stock_cond, &g_stock_lock);
    pthread_mutex_unlock(&g_stock_lock);

    assert(pthread_create(&thWait, NULL, run_teardown_thread, &argWait) == 0);
    usleep(20000);
    assert(pthread_cancel(thWait) == 0);
    assert(pthread_join(thWait, NULL) == 0);
    /* Mutex must be free after cancelled waiter unwinds! */
    assert(pthread_mutex_trylock(&g_seam_td_lock) == 0);
    pthread_mutex_unlock(&g_seam_td_lock);

    pthread_mutex_lock(&g_stock_lock);
    g_hold_in_real_td = 0;
    pthread_cond_broadcast(&g_stock_cond);
    pthread_mutex_unlock(&g_stock_lock);
    assert(pthread_join(thOwn, NULL) == 0);
    assert(cancel_sess.clock_obj == NULL);

    /* 7. Recycled pointer via Create + same-thread re-entrancy. */
    sess.clock_obj = malloc(64);
    g_next_create_session = &sess;
    created = NULL;
    assert(AirPlayReceiverSessionCreate(&created, NULL) == 0 && created == &sess);
    g_reenter_once = 1;
    full_before = g_real_td_full_calls;
    done = 0;
    AirPlayReceiverSessionTearDown(&sess, NULL, -6705, &done);
    assert(done == 1u && g_reenter_once == 0);
    assert(g_real_td_full_calls == full_before + 1);
    assert(sess.clock_obj == NULL);

    /* 8. Eviction across > SEAM_TEARDOWN_SLOTS (16) distinct sessions. */
    fake_session_t pool[20];
    memset(pool, 0, sizeof(pool));
    full_before = g_real_td_full_calls;
    for (int i = 0; i < 20; i++) {
        pool[i].clock_obj = malloc(32);
        g_next_create_session = &pool[i];
        assert(AirPlayReceiverSessionCreate(&created, NULL) == 0);
        done = 0;
        AirPlayReceiverSessionTearDown(&pool[i], NULL, 0, &done);
        assert(done == 1u && pool[i].clock_obj == NULL);
    }
    assert(g_real_td_full_calls == full_before + 20);
    for (int i = 4; i < 20; i++) {
        done = 0;
        AirPlayReceiverSessionTearDown(&pool[i], NULL, 0, &done);
        assert(done == 1u);
    }
    assert(g_real_td_full_calls == full_before + 20);

    /* 9. Round 2 P1: Full teardown arriving while SETUP is in progress must wait
     * until SETUP finishes installing resources, then tear them down cleanly. */
    fake_session_t setup_race = {0};
    g_next_create_session = &setup_race;
    assert(AirPlayReceiverSessionCreate(&created, NULL) == 0);
    g_setup_mode = 2; /* allocate clock and succeed */
    g_hold_in_setup = 1;
    g_entered_setup = 0;
    full_before = g_real_td_full_calls;
    pthread_t thSetup, thStop;
    td_arg_t argStop = { &setup_race, NULL, 0 };
    assert(pthread_create(&thSetup, NULL, run_setup_thread, &setup_race) == 0);
    pthread_mutex_lock(&g_stock_lock);
    while (!g_entered_setup) pthread_cond_wait(&g_stock_cond, &g_stock_lock);
    pthread_mutex_unlock(&g_stock_lock);

    assert(pthread_create(&thStop, NULL, first_teardown_thread, &argStop) == 0);
    usleep(25000);
    assert(g_real_td_full_calls == full_before); /* stop must wait for active SETUP */

    pthread_mutex_lock(&g_stock_lock);
    g_hold_in_setup = 0;
    pthread_cond_broadcast(&g_stock_cond);
    pthread_mutex_unlock(&g_stock_lock);

    assert(pthread_join(thSetup, NULL) == 0);
    assert(pthread_join(thStop, NULL) == 0);
    assert(argStop.done == 1u);
    assert(g_real_td_full_calls == full_before + 1);
    assert(setup_race.clock_obj == NULL);

    /* 10. Round 2 P1: Failed retry starting from DONE that partially allocates
     * and calls stock's internal rollback TearDown must NOT suppress the rollback. */
    g_setup_mode = 3;
    full_before = g_real_td_full_calls;
    assert(AirPlayReceiverSessionSetup(&setup_race, NULL, NULL) != 0);
    assert(g_real_td_full_calls == full_before + 1);
    assert(setup_race.clock_obj == NULL);

    /* 11. Round 2 P2: Cancelled SETUP must release active_setups via cleanup handler. */
    fake_session_t cancel_setup = {0};
    g_next_create_session = &cancel_setup;
    assert(AirPlayReceiverSessionCreate(&created, NULL) == 0);
    g_setup_mode = 2;
    g_hold_in_setup = 1;
    g_entered_setup = 0;
    pthread_t thCancelSetup;
    assert(pthread_create(&thCancelSetup, NULL, run_setup_thread, &cancel_setup) == 0);
    pthread_mutex_lock(&g_stock_lock);
    while (!g_entered_setup) pthread_cond_wait(&g_stock_cond, &g_stock_lock);
    pthread_mutex_unlock(&g_stock_lock);
    assert(pthread_cancel(thCancelSetup) == 0);
    assert(pthread_join(thCancelSetup, NULL) == 0);
    g_hold_in_setup = 0;
    pthread_mutex_lock(&g_seam_td_lock);
    int cidx = seam_slot_find_locked(&cancel_setup);
    assert(cidx >= 0 && g_seam_td_slots[cidx].active_setups == 0);
    pthread_mutex_unlock(&g_seam_td_lock);

    /* 12. Round 2 P2: UNKNOWN scope (CFLite key alloc failure on empty-streams dict)
     * serializes exclusively, blocks concurrent selective, and commits DONE when
     * stock sets local_done=1 (even when caller passed outDone=NULL). */
    fake_session_t unk_sess = {0};
    unk_sess.clock_obj = malloc(64);
    g_next_create_session = &unk_sess;
    assert(AirPlayReceiverSessionCreate(&created, NULL) == 0);
    g_fail_cf_str = 1;
    g_hold_in_real_td = 1;
    g_entered_real_td = 0;
    full_before = g_real_td_full_calls;
    int stream_before = g_real_td_stream_calls;
    td_arg_t argUnk = { &unk_sess, &g_req_empty_marker, 0 };
    td_arg_t argSel2 = { &unk_sess, &g_req_nonempty_marker, 0 };
    pthread_t thUnk, thSel2;
    assert(pthread_create(&thUnk, NULL, first_teardown_thread, &argUnk) == 0);
    pthread_mutex_lock(&g_stock_lock);
    while (!g_entered_real_td) pthread_cond_wait(&g_stock_cond, &g_stock_lock);
    pthread_mutex_unlock(&g_stock_lock);

    g_fail_cf_str = 0;
    assert(pthread_create(&thSel2, NULL, first_teardown_thread, &argSel2) == 0);
    usleep(25000);
    assert(g_real_td_stream_calls == stream_before); /* selective must block behind UNKNOWN */

    pthread_mutex_lock(&g_stock_lock);
    g_hold_in_real_td = 0;
    pthread_cond_broadcast(&g_stock_cond);
    pthread_mutex_unlock(&g_stock_lock);

    assert(pthread_join(thUnk, NULL) == 0);
    assert(pthread_join(thSel2, NULL) == 0);
    assert(argUnk.done == 1u && argSel2.done == 1u);
    assert(g_real_td_full_calls == full_before + 1);
    assert(g_real_td_stream_calls == stream_before);
    assert(unk_sess.clock_obj == NULL);
    /* Subsequent full teardown is suppressed because UNKNOWN committed DONE. */
    AirPlayReceiverSessionTearDown(&unk_sess, NULL, 0, NULL);
    assert(g_real_td_full_calls == full_before + 1);

    /* 13. Stream-type formatting helper used by SETUP/TEARDOWN timing logs. */
    {
        char sbuf[48];
        seam_format_stream_types(NULL, sbuf, sizeof(sbuf));
        assert(strcmp(sbuf, "none") == 0);
        seam_format_stream_types(&g_req_empty_marker, sbuf, sizeof(sbuf));
        assert(strcmp(sbuf, "empty") == 0);
        seam_format_stream_types(&g_req_nonempty_marker, sbuf, sizeof(sbuf));
        assert(strcmp(sbuf, "n=1") == 0);
        g_fail_cf_str = 1;
        seam_format_stream_types(&g_req_nonempty_marker, sbuf, sizeof(sbuf));
        assert(strcmp(sbuf, "unknown") == 0);
        g_fail_cf_str = 0;
    }

    puts("airplay_seams_teardown_test: PASS");
    return 0;
}
