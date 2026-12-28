/* Internal implementation, included by altscreen_hook.c after its session
 * retain/send seam. All stock calls and completions run outside command lock.
 */
#ifndef ALTSCREEN_COMMAND_WORKER_H
#define ALTSCREEN_COMMAND_WORKER_H
#include "../framework/ap_status.h"
static void alt_command_dispose(alt_cmd_item_t *item, int status, int notify) {
    if (notify && item->completion) {
        void (*done)(int, void *, void *) = (void (*)(int, void *, void *))item->completion;
        done(status, NULL, item->ctx);
    }
    if (item->cmd && cf_rel)
        cf_rel(item->cmd);
    memset(item, 0, sizeof(*item));
}
static void alt_command_revoke(uint32_t gen) {
    alt_cmd_item_t retired[ALT_COMMAND_CAPACITY];
    unsigned count, i;
    pthread_mutex_lock(&g_alt_cmd_lock);
    count = alt_command_generation(&g_alt_commands, gen, 0, retired);
    pthread_cond_broadcast(g_alt_cmd_clock.active);
    pthread_mutex_unlock(&g_alt_cmd_lock);
    for (i = 0; i < count; ++i)
        alt_command_dispose(&retired[i], ALT_CMD_SUPERSEDED, 0);
}
static uint64_t alt_command_env_ms(const char *name, unsigned fallback, unsigned low,
                                   unsigned high) {
    const char *value = getenv(name);
    char *end;
    long parsed;
    if (!value || !*value)
        return (uint64_t)fallback * 1000u;
    errno = 0;
    parsed = strtol(value, &end, 10);
    if (errno || *end || parsed < (long)low || parsed > (long)high)
        return (uint64_t)fallback * 1000u;
    return (uint64_t)parsed * 1000u;
}
static int alt_dispatch_zoom(const alt_zoom_dispatch_t *dispatch) {
    void *params = alt_params_new(1), *cmd = NULL, *key = NULL, *session = NULL;
    int valid, rc = kNoMemoryErr;
    if (!params)
        return rc;
    if (set_i64(params, "zoomDirection", dispatch->direction) != 0) {
        cf_rel(params);
        return rc;
    }
    cmd = cf_dictm(0, 0, dict_keycb, dict_valcb);
    if (cmd) {
        if (set_str(cmd, "type", "changeMapZoomLevel") != 0)
            goto done;
        key = cf_str(0, "params", CFENC_UTF8);
        if (!key)
            goto done;
        cf_dictset(cmd, key, params);
        /* Acquire the retained target before committing: acquisition may wait.
         * No session lock is held at the final queue-policy check or SDK call. */
        session = alt_retain_session_for_gen(dispatch->gen);
        if (!session) {
            rc = kUnsupportedErr;
            goto done;
        }
        pthread_mutex_lock(&g_alt_cmd_lock);
        /* Successful validation is the dispatch commit point. Reversal/stop
         * accepted before it cancels this step; afterwards this one committed
         * step is in flight. The SDK remains outside both mutexes. */
        valid = !g_alt_cmd_shutdown &&
                alt_zoom_dispatch_valid(&g_alt_commands, dispatch, alt_timing_now_us());
        pthread_mutex_unlock(&g_alt_cmd_lock);
        rc = valid ? sess_sendcmd(session, cmd, (void *)alt_cmd_done, (void *)"changeMapZoomLevel")
                   : ALT_CMD_SUPERSEDED;
        /* Pace from the completed SDK submission, avoiding catch-up bursts
         * after a slow send. A reversal/new owner keeps its immediate deadline. */
        pthread_mutex_lock(&g_alt_cmd_lock);
        if (valid && g_alt_commands.generation == dispatch->gen &&
            g_alt_commands.zoom_revision == dispatch->revision)
            g_alt_commands.zoom_due_us = alt_timing_now_us() + g_alt_commands.zoom_interval_us;
        pthread_mutex_unlock(&g_alt_cmd_lock);
    }
done:
    if (session && cf_rel)
        cf_rel(session);
    if (key && cf_rel)
        cf_rel(key);
    if (cmd && cf_rel)
        cf_rel(cmd);
    if (cf_rel)
        cf_rel(params);
    return rc;
}
static void *alt_command_worker_main(void *unused) {
    (void)unused;
    for (;;) {
        alt_cmd_item_t item = {0};
        alt_zoom_dispatch_t zoom = {0};
        int choice, rc;
        uint64_t now;
        pthread_mutex_lock(&g_alt_cmd_lock);
        for (;;) {
            now = alt_timing_now_us();
            choice = alt_command_select(&g_alt_commands, now);
            if (g_alt_cmd_shutdown || choice != ALT_COMMAND_NONE)
                break;
            if (g_alt_commands.zoom_steps && now) {
                uint64_t deadline = g_alt_commands.zoom_due_us;
                uint64_t expiry =
                    g_alt_commands.zoom_last_input_us + g_alt_commands.zoom_tail_us + 1u;
                if (deadline > expiry)
                    deadline = expiry;
                (void)alt_condition_wait_until(&g_alt_cmd_clock, &g_alt_cmd_lock, deadline);
            } else
                pthread_cond_wait(g_alt_cmd_clock.active, &g_alt_cmd_lock);
        }
        if (g_alt_cmd_shutdown) {
            g_alt_cmd_exited = 1;
            pthread_cond_broadcast(g_alt_cmd_clock.active);
            pthread_mutex_unlock(&g_alt_cmd_lock);
            return NULL;
        }
        if (choice == ALT_COMMAND_ZOOM)
            alt_zoom_take(&g_alt_commands, now, &zoom);
        else
            alt_command_take(&g_alt_commands, (unsigned)choice, &item);
        pthread_mutex_unlock(&g_alt_cmd_lock);
        if (choice == ALT_COMMAND_ZOOM) {
            (void)alt_dispatch_zoom(&zoom);
            continue;
        }
        /* A recovery request can enter the queue while stopUI is awaiting
         * its ACK. Recheck at dispatch before committing the SDK call. */
        if (item.key == ALT_COMMAND_IDR && altav_keyframes_paused(item.gen))
            rc = ALT_CMD_SUPERSEDED;
        else
            rc = alt_send_locked_for_gen(item.gen, item.cmd, item.completion, item.ctx);
        alt_command_dispose(&item, rc, rc != 0);
        alt_ui_flush_deferred_retry();
    }
}
static int alt_command_start_locked(void) {
    int rc;
    if (g_alt_cmd_shutdown)
        return kUnsupportedErr;
    if (g_alt_cmd_created)
        return 0;
    rc = alt_condition_init(&g_alt_cmd_clock);
    if (rc)
        return kNoMemoryErr;
    g_alt_commands.zoom_interval_us = alt_command_env_ms("ALTSCREEN_ZOOM_INTERVAL_MS", 50, 20, 100);
    g_alt_commands.zoom_tail_us = alt_command_env_ms("ALTSCREEN_ZOOM_TAIL_MS", 250, 100, 1000);
    g_alt_cmd_exited = 0;
    rc = pthread_create(&g_alt_cmd_thread, NULL, alt_command_worker_main, NULL);
    if (!rc)
        g_alt_cmd_created = 1;
    return rc ? kNoMemoryErr : 0;
}
/* Monotonic nightMode (per-generation) and showUI (process-wide) watermarks,
 * guarded by g_alt_cmd_lock. Rejects stale snapshots and retires stale queued
 * showUI items whenever zone/layout/RGI intent advances (#212). */
static uint32_t g_alt_cmd_night_gen;
static uint64_t g_alt_cmd_night_seq;
static uint64_t g_alt_cmd_ui_seq;
/* The LVDS tab outlives a phone session. Each request belongs to a single
 * generation. Guard these fields with g_alt_cmd_lock. */
static int g_alt_map_hidden;
static uint32_t g_alt_stop_gen, g_alt_stop_token, g_alt_resume_gen;
static int g_alt_resume_retried, g_alt_resume_deferred, g_alt_resume_failed;
static unsigned alt_command_evict_show_ui_locked(alt_cmd_item_t out[ALT_COMMAND_CAPACITY]) {
    unsigned i, w = 0, evicted = 0;
    for (i = 0; i < g_alt_commands.count; ++i) {
        if (g_alt_commands.items[i].key == ALT_COMMAND_SHOW_UI ||
            (g_alt_commands.items[i].key == ALT_COMMAND_STOP_UI && !g_alt_map_hidden)) {
            out[evicted++] = g_alt_commands.items[i];
        } else {
            if (w != i) g_alt_commands.items[w] = g_alt_commands.items[i];
            ++w;
        }
    }
    if (w < g_alt_commands.count) {
        memset(&g_alt_commands.items[w], 0,
               (g_alt_commands.count - w) * sizeof(g_alt_commands.items[0]));
        g_alt_commands.count = w;
    }
    return evicted;
}
static void alt_command_ui_advance_watermark(uint64_t new_seq) {
    alt_cmd_item_t evicted[ALT_COMMAND_CAPACITY];
    unsigned count = 0, i;
    if (!new_seq) return;
    pthread_mutex_lock(&g_alt_cmd_lock);
    if (new_seq > g_alt_cmd_ui_seq) {
        g_alt_cmd_ui_seq = new_seq;
        count = alt_command_evict_show_ui_locked(evicted);
    }
    pthread_mutex_unlock(&g_alt_cmd_lock);
    for (i = 0; i < count; ++i)
        alt_command_dispose(&evicted[i], ALT_CMD_SUPERSEDED, 1);
}
static int alt_command_night_watermark(uint32_t gen, uint64_t *seq_out) {
    int live = 0;
    uint64_t seq = 0;
    pthread_mutex_lock(&g_alt_cmd_lock);
    if (!g_alt_cmd_shutdown && g_alt_commands.live && g_alt_commands.generation == gen) {
        live = 1;
        seq = (g_alt_cmd_night_gen == gen) ? g_alt_cmd_night_seq : 0;
    }
    pthread_mutex_unlock(&g_alt_cmd_lock);
    if (seq_out)
        *seq_out = seq;
    return live;
}
/* gen=0 snapshots the current session before admission, never at dispatch time.
 * seq=0 skips sequence gating (used by direct unsequenced callers). */
static int alt_send_async_for_gen_key_seq(uint32_t gen, void *cmd, void *completion, void *ctx,
                                          unsigned key, uint64_t seq) {
    alt_cmd_item_t retired[ALT_COMMAND_CAPACITY], ui_superseded[ALT_COMMAND_CAPACITY];
    alt_cmd_item_t replaced, item = {0};
    unsigned count = 0, ui_sup_count = 0, i;
    int rc, has_replaced = 0;
    if (!cmd || !cf_ret || !cf_rel)
        return kUnsupportedErr;
    if (!gen)
        gen = alt_generation_for_session(NULL);
    if (!alt_generation_is_current(gen))
        return kUnsupportedErr;
    item.gen = gen;
    item.cmd = cf_ret(cmd);
    item.completion = completion;
    item.ctx = ctx;
    item.key = key;
    if (!item.cmd)
        return kNoMemoryErr;
    pthread_mutex_lock(&g_alt_cmd_lock);
    rc = alt_command_start_locked();
    if (!rc) {
        count = alt_command_generation(&g_alt_commands, gen, 1, retired);
        /* Recheck at admission: a builder can race a tab switch. Layout,
         * suggestion and RGI changes cannot wake a hidden map. */
        if ((key == ALT_COMMAND_SHOW_UI && g_alt_map_hidden) ||
            (key == ALT_COMMAND_IDR && altav_keyframes_paused(gen)) ||
            (key == ALT_COMMAND_STOP_UI && (!g_alt_map_hidden || g_alt_stop_gen == gen))) {
            rc = ALT_CMD_SUPERSEDED;
        } else if (key == ALT_COMMAND_NIGHT_MODE && seq != 0 &&
            g_alt_commands.live && g_alt_commands.generation == gen) {
            if (g_alt_cmd_night_gen != gen) {
                g_alt_cmd_night_gen = gen;
                g_alt_cmd_night_seq = 0;
            }
            if (seq < g_alt_cmd_night_seq) {
                rc = ALT_CMD_SUPERSEDED;
            } else {
                rc = alt_command_offer(&g_alt_commands, item, &replaced, &has_replaced);
                rc = rc == -1 ? kUnsupportedErr : rc == -2 ? kNoResourcesErr : rc;
                if (!rc)
                    g_alt_cmd_night_seq = seq;
            }
        } else if (key == ALT_COMMAND_SHOW_UI && seq != 0 &&
                   g_alt_commands.live && g_alt_commands.generation == gen) {
            if (seq < g_alt_cmd_ui_seq) {
                rc = ALT_CMD_SUPERSEDED;
            } else {
                if (seq > g_alt_cmd_ui_seq) {
                    ui_sup_count = alt_command_evict_show_ui_locked(ui_superseded);
                }
                rc = alt_command_offer(&g_alt_commands, item, &replaced, &has_replaced);
                rc = rc == -1 ? kUnsupportedErr : rc == -2 ? kNoResourcesErr : rc;
                if (!rc)
                    g_alt_cmd_ui_seq = seq;
            }
        } else {
            if (key == ALT_COMMAND_STOP_UI) {
                uint32_t token = g_alt_stop_token + 1u;
                item.ctx = (void *)(uintptr_t)(token ? token : 1u);
            }
            rc = alt_command_offer(&g_alt_commands, item, &replaced, &has_replaced);
            rc = rc == -1 ? kUnsupportedErr : rc == -2 ? kNoResourcesErr : rc;
            if (!rc && key == ALT_COMMAND_STOP_UI) {
                /* A rejected stale producer must not invalidate a newer stop's ACK. */
                g_alt_stop_token = (uint32_t)(uintptr_t)item.ctx;
                g_alt_stop_gen = gen;
                altav_pause_keyframes(0);
            }
        }
    }
    if (!rc)
        pthread_cond_signal(g_alt_cmd_clock.active);
    pthread_mutex_unlock(&g_alt_cmd_lock);
    for (i = 0; i < count; ++i)
        alt_command_dispose(&retired[i], ALT_CMD_SUPERSEDED, 0);
    for (i = 0; i < ui_sup_count; ++i)
        alt_command_dispose(&ui_superseded[i], ALT_CMD_SUPERSEDED, 1);
    if (has_replaced)
        alt_command_dispose(&replaced, ALT_CMD_SUPERSEDED, 1);
    if (rc)
        alt_command_dispose(&item, rc, 0);
    return rc;
}
static int alt_send_async_for_gen_key(uint32_t gen, void *cmd, void *completion, void *ctx,
                                      unsigned key) {
    return alt_send_async_for_gen_key_seq(gen, cmd, completion, ctx, key, 0);
}
static int alt_command_zoom(uint32_t gen, int steps) {
    alt_cmd_item_t retired[ALT_COMMAND_CAPACITY];
    unsigned count = 0, i;
    int rc;
    if (!gen)
        gen = alt_generation_for_session(NULL);
    if (!alt_generation_is_current(gen))
        return kUnsupportedErr;
    pthread_mutex_lock(&g_alt_cmd_lock);
    rc = alt_command_start_locked();
    if (!rc) {
        count = alt_command_generation(&g_alt_commands, gen, 1, retired);
        if (alt_zoom_offer(&g_alt_commands, gen, steps, alt_timing_now_us()) < 0)
            rc = kUnsupportedErr;
    }
    pthread_cond_signal(g_alt_cmd_clock.active);
    pthread_mutex_unlock(&g_alt_cmd_lock);
    for (i = 0; i < count; ++i)
        alt_command_dispose(&retired[i], ALT_CMD_SUPERSEDED, 0);
    return rc;
}
static void alt_command_worker_shutdown(void) {
    alt_cmd_item_t retired[ALT_COMMAND_CAPACITY];
    unsigned count, i;
    int collect = 0;
    pthread_t thread;
    uint64_t deadline;
    pthread_mutex_lock(&g_alt_cmd_lock);
    g_alt_cmd_shutdown = 1;
    g_alt_cmd_night_gen = 0;
    g_alt_cmd_night_seq = 0;
    count = alt_command_generation(&g_alt_commands, g_alt_commands.generation, 0, retired);
    pthread_cond_broadcast(g_alt_cmd_clock.active);
    if (g_alt_cmd_created) {
        thread = g_alt_cmd_thread;
        deadline = alt_timing_now_us() + ALT_CMD_SHUTDOWN_WAIT_MS * UINT64_C(1000);
        while (!g_alt_cmd_exited) {
            int rc = alt_condition_wait_until(&g_alt_cmd_clock, &g_alt_cmd_lock, deadline);
            if (rc != 0)
                break;
        }
        if (g_alt_cmd_exited) {
            g_alt_cmd_created = 0;
            collect = 1;
        }
    }
    pthread_mutex_unlock(&g_alt_cmd_lock);
    for (i = 0; i < count; ++i)
        alt_command_dispose(&retired[i], ALT_CMD_SUPERSEDED, 0);
    if (collect)
        pthread_join(thread, NULL);
    else if (g_alt_cmd_created)
        LOG_WARN(LOG_MODULE, "alt command worker stop timed out; process exit retains live work");
}
#endif
