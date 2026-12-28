/*
 * Framework-owned stock libairplay interpositions.
 *
 * Three entry points are wanted by more than one module, and an ELF symbol has
 * exactly one definition in this shared object.  They used to be defined in
 * altscreen_hook.c, which therefore called eight audio functions on the audio
 * module's behalf.  Here the seam belongs to no module: it calls stock, then
 * hands the same objects to every module that declared the matching callback
 * in hook_airplay_seams_t, in module priority order.
 *
 * Nothing in this file knows what any module does with them.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */

#include "hook_framework.h"
#ifdef HOOK_TOUCH_CURSOR
#include "../touch_cursor/pinch.h"
#endif
#include "state_trace.h"

DEFINE_LOG_MODULE(SEAM);

/* Assigned before stock runs, so a late completion from a superseded RTSP
 * session can be recognised as stale by any module that caches per-session
 * state (altScreen's display advert, the audio capture files). */
static volatile uint32_t g_setup_sequence;

/* Per-session teardown & setup lifecycle fence (#215 / CN K1004 core dumps).
 * Stock AirPlayReceiverSessionTearDown reads session->clock (+0x13d0), calls
 * AirTunesClock_Finalize (which joins & frees), and only zeroes the field
 * afterwards; selective audio/screen teardowns also share cleanup helpers
 * (0x26964 / 0x266e4) with full teardown.
 *
 * Rules:
 *  - Full teardown runs at most once per live session lifecycle. Concurrent
 *    callers (full or selective) wait until it finishes (with cancellation
 *    cleanup so a cancelled waiter never leaves the mutex locked), then return
 *    done=1 without re-entering stock. Same-thread re-entry returns done=1.
 *  - Full teardown drains any in-flight selective teardowns on other threads
 *    before entering stock, and late selective teardowns after DONE are
 *    suppressed with done=1.
 *  - Owner threads defer pthread cancellation across teardown ownership so
 *    IN_PROGRESS / active_streams can never be stranded.
 *  - Recycled pointers are cleared in AirPlayReceiverSessionCreate, and a
 *    legitimate SETUP retry on the same connection that succeeds (result==0)
 *    with no intervening teardown transitions DONE -> ALIVE so newly created
 *    stock/module resources will be torn down cleanly. */
#define SEAM_TEARDOWN_SLOTS 16
enum {
    SEAM_TD_EMPTY = 0,
    SEAM_TD_ALIVE = 1,
    SEAM_TD_FULL_IN_PROGRESS = 2,
    SEAM_TD_DONE = 3
};
enum {
    SEAM_TD_SCOPE_UNKNOWN = -1,
    SEAM_TD_SCOPE_SELECTIVE = 0,
    SEAM_TD_SCOPE_FULL = 1
};
typedef struct {
    void *session;
    int state;
    int active_streams;
    pthread_t stream_owner;
    int active_setups;
    pthread_t setup_owner;
    pthread_t full_owner;
    uint64_t slot_gen;
    uint64_t stamp;
    uint64_t td_epoch;
    uint64_t full_commit_epoch;
} seam_teardown_slot_t;

static pthread_mutex_t g_seam_td_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_seam_td_cond = PTHREAD_COND_INITIALIZER;
static seam_teardown_slot_t g_seam_td_slots[SEAM_TEARDOWN_SLOTS];
static uint64_t g_seam_td_stamp;

typedef int   (*fn_sess_create_t)(void **, const void *);
typedef void *(*fn_copyinfo_t)(void *, void *, void *, void *);
typedef int   (*fn_sess_setup_t)(void *, void *, void **);
typedef void  (*fn_sess_teardown_t)(void *, void *, int32_t, uint8_t *);
typedef int   (*fn_sess_control_t)(void *, uint32_t, const void *, const void *,
                                   const void *, void **);

static pthread_once_t g_seam_syms_once = PTHREAD_ONCE_INIT;
static fn_sess_create_t   g_real_sess_create;
static fn_copyinfo_t      g_real_copy_info;
static fn_sess_setup_t    g_real_sess_setup;
static fn_sess_teardown_t g_real_sess_teardown;
static fn_sess_control_t  g_real_sess_control;

static void seam_resolve_syms(void)
{
    g_real_sess_create   = (fn_sess_create_t)dlsym(RTLD_NEXT, "AirPlayReceiverSessionCreate");
    g_real_copy_info     = (fn_copyinfo_t)dlsym(RTLD_NEXT, "AirPlayCopyServerInfo");
    g_real_sess_setup    = (fn_sess_setup_t)dlsym(RTLD_NEXT, "AirPlayReceiverSessionSetup");
    g_real_sess_teardown = (fn_sess_teardown_t)dlsym(RTLD_NEXT, "AirPlayReceiverSessionTearDown");
    g_real_sess_control  = (fn_sess_control_t)dlsym(RTLD_NEXT, "AirPlayReceiverSessionControl");
}

static void seam_ensure_syms(void)
{
    pthread_once(&g_seam_syms_once, seam_resolve_syms);
}

static void seam_unlock_td_mutex(void *arg)
{
    pthread_mutex_unlock((pthread_mutex_t *)arg);
}

static void seam_cond_wait_cancel_safe(void)
{
    pthread_cleanup_push(seam_unlock_td_mutex, &g_seam_td_lock);
    pthread_cond_wait(&g_seam_td_cond, &g_seam_td_lock);
    pthread_cleanup_pop(0);
}

static int seam_slot_find_locked(void *session)
{
    int i;
    for (i = 0; i < SEAM_TEARDOWN_SLOTS; i++) {
        if (g_seam_td_slots[i].state != SEAM_TD_EMPTY &&
            g_seam_td_slots[i].session == session) {
            return i;
        }
    }
    return -1;
}

static int seam_slot_alloc_locked(void *session)
{
    int i, free_idx = -1, oldest_done = -1, oldest_idle_alive = -1;
    int existing = seam_slot_find_locked(session);
    if (existing >= 0) return existing;
    for (i = 0; i < SEAM_TEARDOWN_SLOTS; i++) {
        seam_teardown_slot_t *s = &g_seam_td_slots[i];
        if (s->state == SEAM_TD_EMPTY) {
            if (free_idx < 0) free_idx = i;
        } else if (s->state == SEAM_TD_DONE && s->active_setups == 0 && s->active_streams == 0) {
            if (oldest_done < 0 || s->stamp < g_seam_td_slots[oldest_done].stamp) {
                oldest_done = i;
            }
        } else if (s->state == SEAM_TD_ALIVE && s->active_setups == 0 && s->active_streams == 0) {
            if (oldest_idle_alive < 0 || s->stamp < g_seam_td_slots[oldest_idle_alive].stamp) {
                oldest_idle_alive = i;
            }
        }
    }
    int slot = (free_idx >= 0) ? free_idx : (oldest_done >= 0 ? oldest_done : oldest_idle_alive);
    if (slot < 0) return -1;
    memset(&g_seam_td_slots[slot], 0, sizeof(g_seam_td_slots[slot]));
    g_seam_td_slots[slot].session = session;
    g_seam_td_slots[slot].state = SEAM_TD_ALIVE;
    g_seam_td_slots[slot].slot_gen = ++g_seam_td_stamp;
    g_seam_td_slots[slot].stamp = g_seam_td_slots[slot].slot_gen;
    return slot;
}

static void seam_session_mark_alive(void *session)
{
    int idx;
    if (!session) return;
    pthread_mutex_lock(&g_seam_td_lock);
    idx = seam_slot_find_locked(session);
    if (idx >= 0 && g_seam_td_slots[idx].state == SEAM_TD_DONE &&
        g_seam_td_slots[idx].active_setups == 0 &&
        g_seam_td_slots[idx].active_streams == 0) {
        memset(&g_seam_td_slots[idx], 0, sizeof(g_seam_td_slots[idx]));
        pthread_cond_broadcast(&g_seam_td_cond);
    }
    pthread_mutex_unlock(&g_seam_td_lock);
}

typedef struct {
    void *session;
    int started_from_done;
    int stock_succeeded;
    uint64_t td_epoch_before;
} seam_setup_guard_t;

static void seam_setup_begin(void *session, seam_setup_guard_t *guard)
{
    int idx;
    pthread_t self = pthread_self();
    memset(guard, 0, sizeof(*guard));
    guard->session = session;
    if (!session) return;
    pthread_mutex_lock(&g_seam_td_lock);
    for (;;) {
        idx = seam_slot_find_locked(session);
        if (idx >= 0) {
            seam_teardown_slot_t *s = &g_seam_td_slots[idx];
            if ((s->state == SEAM_TD_FULL_IN_PROGRESS && !pthread_equal(s->full_owner, self)) ||
                (s->active_setups > 0 && !pthread_equal(s->setup_owner, self)) ||
                (s->active_streams > 0 && !pthread_equal(s->stream_owner, self))) {
                seam_cond_wait_cancel_safe();
                continue;
            }
        } else {
            idx = seam_slot_alloc_locked(session);
            if (idx < 0) {
                seam_cond_wait_cancel_safe();
                continue;
            }
        }
        seam_teardown_slot_t *s = &g_seam_td_slots[idx];
        guard->started_from_done = (s->state == SEAM_TD_DONE);
        guard->td_epoch_before = s->td_epoch;
        /* Re-arm DONE -> ALIVE for the SETUP transaction so stock's own internal
         * rollback TearDown can run if partial allocation fails, while external
         * TearDowns serialize behind active_setups until SETUP completes (#215). */
        if (s->state == SEAM_TD_DONE) {
            s->state = SEAM_TD_ALIVE;
        }
        s->active_setups++;
        s->setup_owner = self;
        s->stamp = ++g_seam_td_stamp;
        pthread_mutex_unlock(&g_seam_td_lock);
        return;
    }
}

static void seam_setup_finish(seam_setup_guard_t *guard)
{
    int idx;
    if (!guard || !guard->session) return;
    pthread_mutex_lock(&g_seam_td_lock);
    idx = seam_slot_find_locked(guard->session);
    if (idx >= 0) {
        seam_teardown_slot_t *s = &g_seam_td_slots[idx];
        if (s->active_setups > 0) {
            s->active_setups--;
        }
        /* If SETUP started on a DONE session and stock itself failed without
         * installing resources or running rollback teardown, restore DONE. */
        if (guard->started_from_done &&
            !guard->stock_succeeded &&
            s->active_setups == 0 &&
            s->td_epoch == guard->td_epoch_before &&
            s->state == SEAM_TD_ALIVE) {
            s->state = SEAM_TD_DONE;
            s->stamp = ++g_seam_td_stamp;
        }
        pthread_cond_broadcast(&g_seam_td_cond);
    }
    pthread_mutex_unlock(&g_seam_td_lock);
}

static void seam_setup_cancel_cleanup(void *arg)
{
    seam_setup_finish((seam_setup_guard_t *)arg);
}

/* Returns 1 if caller owns teardown for `session`, 0 if suppressed
 * (re-entrant, concurrent waiter after full completion, or duplicate).
 * On returning 1, pthread cancellation is disabled and *old_cancel_out holds
 * the prior state to restore in seam_teardown_finish().
 * UNKNOWN scope takes exclusive FULL_IN_PROGRESS ownership so it cannot overlap
 * selective or full cleanup, then commits DONE iff stock reports local_done!=0. */
static int seam_teardown_begin(void *session, int scope, const char **why_out,
                               int *owns_exclusive_out, int *old_cancel_out)
{
    int idx;
    pthread_t self = pthread_self();
    int is_exclusive = (scope != SEAM_TD_SCOPE_SELECTIVE);
    int have_snapshot = 0;
    uint64_t entry_slot_gen = 0;
    uint64_t entry_full_epoch = 0;
    if (owns_exclusive_out) *owns_exclusive_out = is_exclusive;
    if (old_cancel_out) *old_cancel_out = PTHREAD_CANCEL_ENABLE;
    if (!session) return 1;

    pthread_mutex_lock(&g_seam_td_lock);
    for (;;) {
        idx = seam_slot_find_locked(session);
        if (have_snapshot) {
            /* If the session slot was recycled or any full teardown committed
             * since this caller first waited, our teardown is already satisfied
             * even if a subsequent SETUP retry already transitioned DONE->ALIVE. */
            if (idx < 0 ||
                g_seam_td_slots[idx].slot_gen != entry_slot_gen ||
                g_seam_td_slots[idx].full_commit_epoch != entry_full_epoch) {
                pthread_mutex_unlock(&g_seam_td_lock);
                if (why_out) *why_out = is_exclusive ? "concurrent" : "concurrent-selective";
                return 0;
            }
        }
        if (idx >= 0) {
            seam_teardown_slot_t *s = &g_seam_td_slots[idx];
            if (!have_snapshot) {
                have_snapshot = 1;
                entry_slot_gen = s->slot_gen;
                entry_full_epoch = s->full_commit_epoch;
            }
            if (s->state == SEAM_TD_FULL_IN_PROGRESS) {
                if (pthread_equal(s->full_owner, self)) {
                    pthread_mutex_unlock(&g_seam_td_lock);
                    if (why_out) *why_out = is_exclusive ? "re-entrant" : "re-entrant-selective";
                    return 0;
                }
                seam_cond_wait_cancel_safe();
                continue;
            }
            if (s->state == SEAM_TD_DONE) {
                pthread_mutex_unlock(&g_seam_td_lock);
                if (why_out) *why_out = is_exclusive ? "duplicate" : "post-done-selective";
                return 0;
            }
            /* Serialize behind any in-flight SETUP or selective teardown on another thread. */
            if ((s->active_setups > 0 && !pthread_equal(s->setup_owner, self)) ||
                (s->active_streams > 0 && !pthread_equal(s->stream_owner, self))) {
                seam_cond_wait_cancel_safe();
                continue;
            }
        } else {
            idx = seam_slot_alloc_locked(session);
            if (idx < 0) {
                seam_cond_wait_cancel_safe();
                continue;
            }
        }
        seam_teardown_slot_t *s = &g_seam_td_slots[idx];
        (void)pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, old_cancel_out);
        if (!is_exclusive) {
            s->active_streams++;
            s->stream_owner = self;
            s->stamp = ++g_seam_td_stamp;
            pthread_mutex_unlock(&g_seam_td_lock);
            if (owns_exclusive_out) *owns_exclusive_out = 0;
            return 1;
        }
        s->state = SEAM_TD_FULL_IN_PROGRESS;
        s->full_owner = self;
        s->stamp = ++g_seam_td_stamp;
        pthread_mutex_unlock(&g_seam_td_lock);
        if (owns_exclusive_out) *owns_exclusive_out = 1;
        return 1;
    }
}

static void seam_teardown_finish(void *session, int owns_exclusive,
                                 int commit_done, int old_cancel)
{
    int idx;
    if (!session) return;
    pthread_mutex_lock(&g_seam_td_lock);
    idx = seam_slot_find_locked(session);
    if (idx >= 0) {
        seam_teardown_slot_t *s = &g_seam_td_slots[idx];
        if (owns_exclusive) {
            if (s->state == SEAM_TD_FULL_IN_PROGRESS) {
                s->state = commit_done ? SEAM_TD_DONE : SEAM_TD_ALIVE;
                if (commit_done) s->full_commit_epoch++;
                s->td_epoch++;
                s->stamp = ++g_seam_td_stamp;
            }
        } else {
            if (s->active_streams > 0) {
                s->active_streams--;
            }
            s->stamp = ++g_seam_td_stamp;
        }
    }
    pthread_cond_broadcast(&g_seam_td_cond);
    pthread_mutex_unlock(&g_seam_td_lock);
    (void)pthread_setcancelstate(old_cancel, NULL);
}

static void seam_enter(void);

HOOK_EXPORT int AirPlayReceiverSessionCreate(void **outSession, const void *inParams)
{
    int rc;

    seam_enter();
    seam_ensure_syms();
    if (!g_real_sess_create) { LOG_ERROR(LOG_MODULE, "SessionCreate real==NULL"); return kBadReferenceErr; }

    rc = g_real_sess_create(outSession, inParams);
    if (rc == 0 && outSession && *outSession) {
        seam_session_mark_alive(*outSession);
    }
    return rc;
}
#if ENABLE_STATE_TRACE
static pthread_mutex_t g_airplay_trace_lock = PTHREAD_MUTEX_INITIALIZER;
static void *g_airplay_trace_session;
static uint32_t g_airplay_trace_generation;
static uint32_t g_airplay_trace_setup_ordinal;

static uint32_t seam_trace_note_session(void *session, int *is_new,
                                        uint32_t *setup_ordinal)
{
    uint32_t generation;
    pthread_mutex_lock(&g_airplay_trace_lock);
    *is_new = 0;
    if (session && session != g_airplay_trace_session) {
        g_airplay_trace_session = session;
        g_airplay_trace_generation++;
        if (!g_airplay_trace_generation) g_airplay_trace_generation++;
        g_airplay_trace_setup_ordinal = 0;
        *is_new = 1;
    }
    *setup_ordinal = ++g_airplay_trace_setup_ordinal;
    generation = g_airplay_trace_generation;
    pthread_mutex_unlock(&g_airplay_trace_lock);
    return generation;
}

static uint32_t seam_trace_current_session(void *session)
{
    uint32_t generation;
    pthread_mutex_lock(&g_airplay_trace_lock);
    generation = session && session == g_airplay_trace_session ?
                 g_airplay_trace_generation : 0;
    pthread_mutex_unlock(&g_airplay_trace_lock);
    return generation;
}

static uint32_t seam_trace_end_session(void *session, int full)
{
    uint32_t generation;
    pthread_mutex_lock(&g_airplay_trace_lock);
    generation = session && session == g_airplay_trace_session ?
                 g_airplay_trace_generation : 0;
    if (full && generation) {
        g_airplay_trace_session = 0;
        g_airplay_trace_setup_ordinal = 0;
    }
    pthread_mutex_unlock(&g_airplay_trace_lock);
    return generation;
}
#endif

static uint64_t seam_now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

/* Stock treats NULL, missing streams and an empty streams array alike. Resolve
 * only the CFLite readers needed here, independently of optional modules. */
static pthread_once_t seam_teardown_once = PTHREAD_ONCE_INIT;
static void *(*seam_td_string)(void *, const char *, unsigned);
static void *(*seam_td_typed_get)(const void *, const void *, uint32_t, int32_t *);
static uint32_t (*seam_td_array_type)(void);
static int (*seam_td_count)(const void *);
static void (*seam_td_release)(const void *);
static void *(*seam_td_at)(const void *, int);
static uint32_t (*seam_td_dict_type)(void);
static uint32_t (*seam_td_get_type)(const void *);
static int64_t (*seam_td_dict_i64)(const void *, const void *, int *);

static void seam_teardown_resolve(void)
{
    seam_td_string = (void *(*)(void *, const char *, unsigned))
        dlsym(RTLD_DEFAULT, "CFStringCreateWithCString");
    seam_td_typed_get = (void *(*)(const void *, const void *, uint32_t, int32_t *))
        dlsym(RTLD_DEFAULT, "CFDictionaryGetTypedValue");
    seam_td_array_type = (uint32_t (*)(void))dlsym(RTLD_DEFAULT, "CFArrayGetTypeID");
    seam_td_count = (int (*)(const void *))dlsym(RTLD_DEFAULT, "CFArrayGetCount");
    seam_td_release = (void (*)(const void *))dlsym(RTLD_DEFAULT, "CFRelease");
    seam_td_at = (void *(*)(const void *, int))dlsym(RTLD_DEFAULT, "CFArrayGetValueAtIndex");
    seam_td_dict_type = (uint32_t (*)(void))dlsym(RTLD_DEFAULT, "CFDictionaryGetTypeID");
    seam_td_get_type = (uint32_t (*)(const void *))dlsym(RTLD_DEFAULT, "CFGetTypeID");
    seam_td_dict_i64 = (int64_t (*)(const void *, const void *, int *))
        dlsym(RTLD_DEFAULT, "CFDictionaryGetInt64");
}

static void seam_format_stream_types(void *request, char *out, size_t cap)
{
    void *k_streams, *k_type, *streams;
    int count, i;
    size_t pos = 0;

    if (!out || cap == 0) return;
    if (!request) {
        snprintf(out, cap, "none");
        return;
    }
    pthread_once(&seam_teardown_once, seam_teardown_resolve);
    if (!seam_td_string || !seam_td_typed_get || !seam_td_array_type ||
        !seam_td_count || !seam_td_release) {
        snprintf(out, cap, "unknown");
        return;
    }
    k_streams = seam_td_string(NULL, "streams", 0x08000100);
    if (!k_streams) {
        snprintf(out, cap, "unknown");
        return;
    }
    streams = seam_td_typed_get(request, k_streams, seam_td_array_type(), NULL);
    seam_td_release(k_streams);
    if (!streams) {
        snprintf(out, cap, "none");
        return;
    }
    count = seam_td_count(streams);
    if (count <= 0) {
        snprintf(out, cap, "empty");
        return;
    }
    if (!seam_td_at || !seam_td_dict_type || !seam_td_get_type || !seam_td_dict_i64) {
        snprintf(out, cap, "n=%d", count);
        return;
    }
    k_type = seam_td_string(NULL, "type", 0x08000100);
    if (!k_type) {
        snprintf(out, cap, "n=%d", count);
        return;
    }
    out[0] = '\0';
    for (i = 0; i < count && i < 8; i++) {
        void *item = seam_td_at(streams, i);
        int err = 0;
        int64_t stype = -1;
        int n;
        if (item && seam_td_get_type(item) == seam_td_dict_type()) {
            stype = seam_td_dict_i64(item, k_type, &err);
            if (err) stype = -1;
        }
        n = snprintf(out + pos, cap - pos, "%s%lld", pos ? "," : "", (long long)stype);
        if (n < 0 || (size_t)n >= cap - pos) {
            pos = cap - 1;
            break;
        }
        pos += (size_t)n;
    }
    if (count > 8 && pos + 4 < cap) {
        snprintf(out + pos, cap - pos, ",...");
    }
    seam_td_release(k_type);
}

/* Every seam enters the framework the way the Cinemo boundaries do.  By the
 * time AirPlay runs, iAP2 has long since initialised the framework; calling
 * again is idempotent and guarantees the module table is populated even if
 * some future build reaches AirPlay first. */
static void seam_enter(void)
{
    hook_framework_init();
}

/* ── AirPlayCopyServerInfo ──────────────────────────────────────────────────
 * Returns the mutable /info dictionary stock just built, immediately before
 * dio serialises it into the HTTP response the phone reads.  Modules mutate it
 * in priority order; the _final pass runs after every mutation, for modules
 * that capture the finished object. */
HOOK_EXPORT void *AirPlayCopyServerInfo(void *session, void *qualifier, void *macAddr, void *outErr)
{
    void *info;
    size_t i, n;

    seam_enter();
    seam_ensure_syms();
    if (!g_real_copy_info) { LOG_ERROR(LOG_MODULE, "AirPlayCopyServerInfo real==NULL"); return 0; }

#ifdef HOOK_TOUCH_CURSOR
    /* Descriptor promotion only: ownership binds on a successful SETUP response
     * so a late/out-of-order /info cannot steal or resurrect a session owner. */
    cursor_pinch_prepare(NULL);
#endif
    info = g_real_copy_info(session, qualifier, macAddr, outErr);

    /* Unconditional: this is the ONLY seam that proves the phone reached us over
     * the carplay0 IP link.  Everything a module does below runs after control
     * SETUP, so a generation that never starts CarPlay used to leave no trace
     * here at all.  A failing generation WITH this line means NCM/HTTP are up
     * and the phone read /info and then declined CarPlay (protocol/content —
     * ours); a failing generation WITHOUT it means the phone never reached us
     * (cable/pairing). */
    {
        static int info_calls;
        int call_num = ++info_calls;
        hook_note_ncm_carrier("airplay_info");
        LOG_INFO(LOG_MODULE, "/info #%d session=%p qualifier=%p out=%p",
                 call_num, session, qualifier, info);
        STATE_TRACE("AIRPLAY_INFO",
                    "air_gen=%u session=%p response=%d call=%d",
                    (unsigned)seam_trace_current_session(session), session,
                    info ? 1 : 0, call_num);
        (void)call_num;
    }
    if (!info) return info;

    n = hook_framework_module_count();
    for (i = 0; i < n; i++) {
        const hook_module_def_t *def = hook_framework_module_at(i);
        if (def && def->airplay.on_server_info) def->airplay.on_server_info(session, info);
    }
    for (i = 0; i < n; i++) {
        const hook_module_def_t *def = hook_framework_module_at(i);
        if (def && def->airplay.on_server_info_final)
            def->airplay.on_server_info_final(session, info);
    }
    return info;
}

/* ── AirPlayReceiverSessionSetup ────────────────────────────────────────────
 * Modules see the request before stock (the only chance to record what stock
 * is about to reject), then the response.  `result` is threaded through every
 * callback exactly the way the old single wrapper threaded its local `ret`: a
 * module gates its own work on setup->result == 0 and writes a non-zero error
 * into it when it cannot fulfil the contract it just advertised. */
HOOK_EXPORT int AirPlayReceiverSessionSetup(void *session, void *request, void **respOut)
{
    hook_setup_ctx_t setup;
    seam_setup_guard_t guard;
    uint64_t callMs, preStartMs, beginMs, realDoneMs, doneMs;
    unsigned long waitMs, preMs, realMs, hookMs, totalMs;
    char streamsBuf[48];
#if ENABLE_STATE_TRACE
    uint32_t airplayGeneration, setupOrdinal;
    int newSession;
#endif
    size_t i, n;

    seam_enter();
    seam_ensure_syms();
    if (!g_real_sess_setup) { LOG_ERROR(LOG_MODULE, "SessionSetup real==NULL"); return kBadReferenceErr; }

    callMs = seam_now_ms();
    seam_setup_begin(session, &guard);
    pthread_cleanup_push(seam_setup_cancel_cleanup, &guard);
    preStartMs = seam_now_ms();
    /* Capture original wire stream types inside the SETUP fence before pre-hooks
     * (e.g. wireless 102->100 alias) so concurrent TearDown cannot race request. */
    seam_format_stream_types(request, streamsBuf, sizeof(streamsBuf));

    memset(&setup, 0, sizeof(setup));
    setup.session = session;
    setup.request = request;
    setup.sequence = __sync_add_and_fetch(&g_setup_sequence, 1);
#if ENABLE_STATE_TRACE
    airplayGeneration = seam_trace_note_session(session, &newSession,
                                                &setupOrdinal);
#endif
    STATE_TRACE("AIRPLAY_SETUP_BEGIN",
                "setup_seq=%u air_gen=%u setup_ordinal=%u session_edge=%s "
                "session=%p request=%d",
                (unsigned)setup.sequence, (unsigned)airplayGeneration,
                (unsigned)setupOrdinal, newSession ? "new" : "existing",
                session, request ? 1 : 0);

    n = hook_framework_module_count();
    for (i = 0; i < n; i++) {
        const hook_module_def_t *def = hook_framework_module_at(i);
        if (def && def->airplay.on_setup_request) def->airplay.on_setup_request(&setup);
    }

    beginMs = seam_now_ms();
    if (!setup.result) {
        setup.result = g_real_sess_setup(session, request, respOut);
        if (setup.result == 0) guard.stock_succeeded = 1;
    } else if (respOut) {
        *respOut = NULL;
    }
    realDoneMs = seam_now_ms();

    /* Run even when stock produced no response: recording that stock rejected
     * a stream outright is exactly what the type-103 work needed.  A callback
     * that needs the dictionary checks setup->response itself. */
    setup.response = (respOut && *respOut) ? *respOut : NULL;
    for (i = 0; i < n; i++) {
        const hook_module_def_t *def = hook_framework_module_at(i);
        if (def && def->airplay.on_setup_response) def->airplay.on_setup_response(&setup);
    }
    for (i = 0; i < n; i++) {
        const hook_module_def_t *def = hook_framework_module_at(i);
        if (def && def->airplay.on_setup_response_final)
            def->airplay.on_setup_response_final(&setup);
    }

    pthread_cleanup_pop(1);

    doneMs = seam_now_ms();
    waitMs = (callMs && preStartMs >= callMs) ? (unsigned long)(preStartMs - callMs) : 0;
    preMs  = (preStartMs && beginMs >= preStartMs) ? (unsigned long)(beginMs - preStartMs) : 0;
    realMs = (beginMs && realDoneMs >= beginMs) ? (unsigned long)(realDoneMs - beginMs) : 0;
    hookMs = (realDoneMs && doneMs >= realDoneMs) ? (unsigned long)(doneMs - realDoneMs) : 0;
    totalMs = waitMs + preMs + realMs + hookMs;
    if (waitMs >= 500UL || preMs >= 500UL || realMs >= 2000UL || hookMs >= 500UL) {
        LOG_WARN(LOG_MODULE,
                 "STARTUP SETUP timing seq=%u streams=%s wait=%lums pre=%lums real=%lums hook=%lums total=%lums ret=%d%s",
                 (unsigned)setup.sequence, streamsBuf, waitMs, preMs, realMs, hookMs, totalMs,
                 setup.result, ap_status(setup.result));
    } else {
        LOG_INFO(LOG_MODULE,
                 "STARTUP SETUP timing seq=%u streams=%s wait=%lums pre=%lums real=%lums hook=%lums total=%lums ret=%d%s",
                 (unsigned)setup.sequence, streamsBuf, waitMs, preMs, realMs, hookMs, totalMs,
                 setup.result, ap_status(setup.result));
    }
    (void)streamsBuf; (void)waitMs; (void)preMs; (void)realMs; (void)hookMs; (void)totalMs;
    STATE_TRACE("AIRPLAY_SETUP_DONE",
                "setup_seq=%u air_gen=%u setup_ordinal=%u result=%d "
                "response=%d real_ms=%lu hook_ms=%lu",
                (unsigned)setup.sequence, (unsigned)airplayGeneration,
                (unsigned)setupOrdinal, setup.result,
                setup.response ? 1 : 0, realMs, hookMs);
    return setup.result;
}

static int seam_teardown_classify(void *request)
{
    void *key, *streams;
    int full;
    if (!request) return SEAM_TD_SCOPE_FULL;
    pthread_once(&seam_teardown_once, seam_teardown_resolve);
    if (!seam_td_string || !seam_td_typed_get || !seam_td_array_type ||
        !seam_td_count || !seam_td_release) {
        LOG_ERROR(LOG_MODULE, "Cannot classify TEARDOWN: CFLite readers unavailable");
        return SEAM_TD_SCOPE_UNKNOWN;
    }
    key = seam_td_string(NULL, "streams", 0x08000100);
    if (!key) return SEAM_TD_SCOPE_UNKNOWN;
    streams = seam_td_typed_get(request, key, seam_td_array_type(), NULL);
    full = !streams || seam_td_count(streams) == 0;
    seam_td_release(key);
    return full ? SEAM_TD_SCOPE_FULL : SEAM_TD_SCOPE_SELECTIVE;
}

/* ── AirPlayReceiverSessionTearDown ─────────────────────────────────────────
 * Normalize full-session requests to NULL for module callbacks; preserve the
 * original dictionary for stock. Nonempty lists remain selective. Every
 * module runs BEFORE stock, because stock frees the session
 * fields the modules' receiver threads are still reading.
 *
 * Deliberately NO HOOK_EVENT_DISCONNECT here.  A full AirPlay teardown is an
 * AirPlay-layer event; the iAP2 link (and thus RGD component_valid) survives
 * it.  Firing DISCONNECT would clear RGD state that only a new iAP2 Identify
 * restores, stranding RGI dead across an AirPlay restart.  The authoritative
 * per-session reset stays on IAP2_MSG_IDENTIFY_START. */
HOOK_EXPORT void AirPlayReceiverSessionTearDown(void *session, void *request, int32_t reason, uint8_t *outDone)
{
    size_t i, n;
    int scope, full, owns_exclusive = 0, old_cancel = PTHREAD_CANCEL_ENABLE;
    uint8_t local_done = 0;
    const char *skip_why = NULL;
    char streamsBuf[48];
    uint64_t callMs, beginMs, preDoneMs, realDoneMs, doneMs;
    unsigned long waitMs, preMs, realMs, finalMs, totalMs;

    seam_enter();
    seam_ensure_syms();
    scope = seam_teardown_classify(request);
    full = (scope == SEAM_TD_SCOPE_FULL);
    callMs = seam_now_ms();

    if (session && !seam_teardown_begin(session, scope, &skip_why, &owns_exclusive, &old_cancel)) {
        LOG_WARN(LOG_MODULE,
                 "suppressed %s AirPlayReceiverSessionTearDown scope=%d session=%p reason=%d",
                 skip_why ? skip_why : "duplicate", scope, session, (int)reason);
        if (outDone) *outDone = 1u;
        return;
    }
    beginMs = seam_now_ms();
    /* Capture original wire stream types inside teardown ownership before
     * on_teardown mutates 102->100. */
    seam_format_stream_types(request, streamsBuf, sizeof(streamsBuf));

    STATE_TRACE("AIRPLAY_TEARDOWN",
                "air_gen=%u scope=%s session=%p reason=%d request=%d",
                (unsigned)seam_trace_end_session(session, full),
                full ? "full" : (scope == SEAM_TD_SCOPE_UNKNOWN ? "unknown" : "stream"),
                session, (int)reason,
                request ? 1 : 0);

    n = hook_framework_module_count();
    for (i = 0; i < n; i++) {
        const hook_module_def_t *def = hook_framework_module_at(i);
        if (def && def->airplay.on_teardown)
            def->airplay.on_teardown(session, full ? NULL : request, reason);
    }
    preDoneMs = seam_now_ms();

    if (!g_real_sess_teardown) {
        LOG_ERROR(LOG_MODULE, "SessionTearDown real==NULL");
        local_done = full ? 1u : 0u;
        if (outDone) *outDone = local_done;
        if (session) seam_teardown_finish(session, owns_exclusive, full, old_cancel);
        return;
    }
    g_real_sess_teardown(session, request, reason, &local_done);
    realDoneMs = seam_now_ms();
    if (outDone) *outDone = local_done;
    int actual_full = full || (scope == SEAM_TD_SCOPE_UNKNOWN && local_done != 0);
    for (i = 0; i < n; i++) {
        const hook_module_def_t *def = hook_framework_module_at(i);
        if (def && def->airplay.on_teardown_final)
            def->airplay.on_teardown_final(session, actual_full ? NULL : request, reason);
    }
    if (session) seam_teardown_finish(session, owns_exclusive, actual_full, old_cancel);
    doneMs = seam_now_ms();

    waitMs  = (callMs && beginMs >= callMs) ? (unsigned long)(beginMs - callMs) : 0;
    preMs   = (beginMs && preDoneMs >= beginMs) ? (unsigned long)(preDoneMs - beginMs) : 0;
    realMs  = (preDoneMs && realDoneMs >= preDoneMs) ? (unsigned long)(realDoneMs - preDoneMs) : 0;
    finalMs = (realDoneMs && doneMs >= realDoneMs) ? (unsigned long)(doneMs - realDoneMs) : 0;
    totalMs = waitMs + preMs + realMs + finalMs;
    if (waitMs >= 500UL || preMs >= 500UL || realMs >= 500UL || finalMs >= 500UL) {
        LOG_WARN(LOG_MODULE,
                 "TEARDOWN timing scope=%s streams=%s reason=%d wait=%lums pre=%lums real=%lums final=%lums total=%lums done=%u",
                 full ? "full" : (scope == SEAM_TD_SCOPE_UNKNOWN ? "unknown" : "stream"),
                 streamsBuf, (int)reason, waitMs, preMs, realMs, finalMs, totalMs,
                 (unsigned)local_done);
    } else {
        LOG_INFO(LOG_MODULE,
                 "TEARDOWN timing scope=%s streams=%s reason=%d wait=%lums pre=%lums real=%lums final=%lums total=%lums done=%u",
                 full ? "full" : (scope == SEAM_TD_SCOPE_UNKNOWN ? "unknown" : "stream"),
                 streamsBuf, (int)reason, waitMs, preMs, realMs, finalMs, totalMs,
                 (unsigned)local_done);
    }
    (void)streamsBuf; (void)waitMs; (void)preMs; (void)realMs; (void)finalMs; (void)totalMs;
}

/* ── AirPlayReceiverSessionControl ──────────────────────────────────────────
 * Stock 210's _requestProcessCommand calls this exported entry through the PLT
 * for every RTSP POST /command request.  Modules run in priority order before
 * stock (where a module may claim commands stock 210 rejects with -6714, such
 * as suggestUI, by setting control.handled = 1) and after stock (where audio
 * caches/publishes the realtime render clock on updateFeedback). */
HOOK_EXPORT int AirPlayReceiverSessionControl(void *session, uint32_t flags, const void *command,
                                              const void *qualifier, const void *params,
                                              void **responseOut)
{
    hook_control_ctx_t control;
    size_t i, n;

    seam_enter();
    seam_ensure_syms();

    memset(&control, 0, sizeof(control));
    control.session = session;
    control.flags = flags;
    control.command = command;
    control.qualifier = qualifier;
    control.params = params;
    control.response_out = responseOut;
    control.feedback_nonmedia = 1;

    n = hook_framework_module_count();
    for (i = 0; i < n; i++) {
        const hook_module_def_t *def = hook_framework_module_at(i);
        if (def && def->airplay.on_control)
            def->airplay.on_control(&control);
    }

    if (!control.handled) {
        if (!g_real_sess_control) {
            LOG_ERROR(LOG_MODULE, "SessionControl real==NULL");
            return kNotHandledErr;
        }
        control.result = g_real_sess_control(session, flags, command, qualifier, params, responseOut);
    }

    for (i = 0; i < n; i++) {
        const hook_module_def_t *def = hook_framework_module_at(i);
        if (def && def->airplay.on_control_response)
            def->airplay.on_control_response(&control);
    }
    return control.result;
}
