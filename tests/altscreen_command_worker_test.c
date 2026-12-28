/* Actual native hook worker; CFLite, SDK send and bus are deterministic leaves.
 */
#define ENABLE_LOGGING 0
#include "../hook/altscreen/altscreen_hook.c"
#include <assert.h>

typedef struct fake_cf {
    int refs, session;
    char text[128], type[48], uuid[64], url[128];
    int64_t value;
    struct fake_cf *params;
} fake_cf_t;
static unsigned live_objects;
/* Fault switches are changed before thread start or while the SDK hold blocks
 * the only worker; there is no concurrent CF construction in these cases. */
static const char *fail_string;
static const char *fail_number;
static int fail_allocation_at, fault_hit, fail_append;
static fake_cf_t fake_bool_true, fake_bool_false;
static uint64_t test_night_seq;
static pthread_mutex_t test_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t test_cond = PTHREAD_COND_INITIALIZER;
static int hold, entered, fail_view, fail_show_ui, reject_stop_ui;
static int queue_idr_before_stop_ack, saturate_on_reject;
static struct {
    char type[48], url[128];
    int value, session;
    uint64_t time;
} sent[512];
static unsigned sent_count, ack_count;
static struct {
    int mode, status;
} acks[512];
static fake_cf_t *make_object(void) {
    if (fail_allocation_at > 0 && --fail_allocation_at == 0) {
        fault_hit = 1;
        return NULL;
    }
    fake_cf_t *p = calloc(1, sizeof(*p));
    assert(p);
    p->refs = 1;
    __sync_add_and_fetch(&live_objects, 1);
    return p;
}
static void *retain_object(void *p) {
    assert(p);
    assert(__sync_add_and_fetch(&((fake_cf_t *)p)->refs, 1) > 1);
    return p;
}
static void release_object(void *p) {
    if (!p)
        return;
    fake_cf_t *f = p;
    int refs = __sync_sub_and_fetch(&f->refs, 1);
    assert(refs >= 0);
    if (!refs) {
        release_object(f->params);
        free(f);
        __sync_sub_and_fetch(&live_objects, 1);
    }
}
static void *make_string(void *a, const char *text, unsigned encoding) {
    (void)a;
    (void)encoding;
    if (fail_string && !strcmp(fail_string, text))
        return NULL;
    fake_cf_t *p = make_object();
    if (!p)
        return NULL;
    snprintf(p->text, sizeof(p->text), "%s", text);
    return p;
}
static void *make_dict(void *a, int n, const void *k, const void *v) {
    (void)a;
    (void)n;
    (void)k;
    (void)v;
    return make_object();
}
static void *make_array(void *a, int n, const void *cb) {
    (void)a;
    (void)n;
    (void)cb;
    return make_object();
}
static int array_append(void *a, int64_t n) {
    (void)a;
    (void)n;
    return fail_append ? -1 : 0;
}
/* GCC/ASan keeps the hook's public module table and its unreachable receiver
 * callbacks. Provide fail-closed leaves rather than depending on linker GC. */
int altav_async_start(void (*failed)(uint32_t, void *), void *context) {
    assert(!"unexpected forwarding worker start");
    return -1;
}
hook_result_t bus_on(uint16_t type, bus_handler_t handler, void *ctx) {
    assert(!"unexpected bus registration");
    return -1;
}
void altav_shutdown(void) { assert(!"unexpected forwarding shutdown"); }
int altav_claim(uint32_t gen) {
    assert(!"unexpected receiver claim");
    return 0;
}
int altav_is_owner(uint32_t gen) {
    assert(!"unexpected receiver owner check");
    return 0;
}
int altav_enqueue_config(uint32_t gen, const uint8_t *config, uint32_t len) {
    assert(!"unexpected receiver config");
    return -1;
}
int altav_enqueue_owned(uint32_t gen, uint8_t **data, uint32_t *capacity,
                        const alt_avcc_frame_t *info, const alt_frame_meta_t *meta) {
    assert(!"unexpected receiver frame");
    return -1;
}
int altav_take_failure(uint32_t gen) {
    assert(!"unexpected receiver failure check");
    return 0;
}
void altav_note_input_loss(uint32_t gen) { assert(!"unexpected receiver input loss"); }
void altav_shutdown_if_owner(uint32_t gen) { assert(!"unexpected receiver owner shutdown"); }
uint8_t *hook_identify_grow(hook_context_t *ctx, size_t len, size_t new_len, size_t *out_cap) {
    assert(!"unexpected identify grow");
    return NULL;
}
static void dict_set(void *dict, const void *key, const void *value) {
    fake_cf_t *d = dict;
    const fake_cf_t *k = key, *v = value;
    if (!strcmp(k->text, "params")) {
        release_object(d->params);
        d->params = retain_object((void *)v);
    } else if (!strcmp(k->text, "type"))
        snprintf(d->type, sizeof(d->type), "%.*s", (int)sizeof(d->type) - 1, v->text);
    else if (!strcmp(k->text, "uuid"))
        snprintf(d->uuid, sizeof(d->uuid), "%.*s", (int)sizeof(d->uuid) - 1, v->text);
    else if (!strcmp(k->text, "url"))
        snprintf(d->url, sizeof(d->url), "%.*s", (int)sizeof(d->url) - 1, v->text);
    else if (!strcmp(k->text, "nightMode")) {
        assert(cf_bool_true && cf_bool_false && (v == cf_bool_true || v == cf_bool_false));
        d->value = (v == cf_bool_true) ? 1 : 0;
    }
}
static uint8_t fake_getcstr(const void *cf, char *buf, int max, uint32_t enc) {
    const fake_cf_t *f = cf;
    (void)enc;
    if (!f || !buf || max <= 0)
        return 0;
    snprintf(buf, (size_t)max, "%s", f->text);
    return 1;
}
static int dict_integer(void *dict, const void *key, int64_t value) {
    fake_cf_t *d = dict;
    const fake_cf_t *k = key;
    if (fail_number && !strcmp(fail_number, k->text))
        return -6728;
    fake_cf_t *number = make_object();
    if (!number)
        return -6728;
    if (!strcmp(k->text, "zoomDirection") || !strcmp(k->text, "viewAreaIndex") ||
        !strcmp(k->text, "nightMode")) {
        if (!strcmp(k->text, "nightMode"))
            assert(!cf_bool_true || !cf_bool_false);
        d->value = value;
    }
    release_object(number);
    return 0;
}
static uint32_t paused_gen;
void altav_pause_keyframes(uint32_t gen) { __atomic_store_n(&paused_gen, gen, __ATOMIC_RELEASE); }
int altav_keyframes_paused(uint32_t gen) {
    return gen && __atomic_load_n(&paused_gen, __ATOMIC_ACQUIRE) == gen;
}
int altav_keyframe_permit(uint32_t gen, unsigned kind) {
    (void)gen;
    return kind == ALT_KEYFRAME_UI;
}
hook_result_t bus_send(uint16_t type, uint8_t flags, const uint8_t *payload, uint32_t len) {
    (void)flags;
    assert(type == CMD_ALT_ZONE_ACK && len == 5);
    pthread_mutex_lock(&g_alt_cmd_lock);
    pthread_mutex_unlock(&g_alt_cmd_lock);
    const uint8_t *p = payload;
    int status = (int)((uint32_t)p[1] | ((uint32_t)p[2] << 8) | ((uint32_t)p[3] << 16) |
                       ((uint32_t)p[4] << 24));
    pthread_mutex_lock(&test_lock);
    assert(ack_count < 512);
    acks[ack_count].mode = p[0];
    acks[ack_count++].status = status;
    pthread_cond_broadcast(&test_cond);
    pthread_mutex_unlock(&test_lock);
    return 0;
}
static void fill_urgent_queue(void) {
    fake_cf_t *busy = make_object();
    snprintf(busy->type, sizeof(busy->type), "busy");
    pthread_mutex_lock(&g_alt_cmd_lock);
    for (unsigned i = 0; i < ALT_COMMAND_CAPACITY; ++i) {
        alt_cmd_item_t item = { .gen = 1, .cmd = retain_object(busy), .key = ALT_COMMAND_IDR };
        alt_cmd_item_t replaced;
        int replaced_any;
        assert(!alt_command_offer(&g_alt_commands, item, &replaced, &replaced_any));
        assert(!replaced_any);
    }
    pthread_mutex_unlock(&g_alt_cmd_lock);
    release_object(busy);
}
static int send_command(void *session, void *command, void *completion, void *ctx) {
    fake_cf_t *s = session, *c = command;
    pthread_mutex_lock(&g_alt_cmd_lock);
    pthread_mutex_unlock(&g_alt_cmd_lock);
    pthread_mutex_lock(&test_lock);
    assert(sent_count < 512);
    unsigned n = sent_count++;
    snprintf(sent[n].type, sizeof(sent[n].type), "%s", c->type);
    snprintf(sent[n].url, sizeof(sent[n].url), "%s", c->params ? c->params->url : "");
    sent[n].value = c->params ? (int)c->params->value : 0;
    sent[n].session = s->session;
    sent[n].time = alt_timing_now_us();
    if (!strcmp(c->type, "changeMapZoomLevel") || !strcmp(c->type, "forceKeyFrame") ||
        !strcmp(c->type, "showUI") || !strcmp(c->type, "stopUI") || !strcmp(c->type, "setNightMode"))
        assert(c->params && !strcmp(c->params->uuid, CLUSTER_DISPLAY_UUID));
    if (!strcmp(c->type, "hold")) {
        entered = 1;
        pthread_cond_broadcast(&test_cond);
        while (hold)
            pthread_cond_wait(&test_cond, &test_lock);
        entered = 0; /* left the hold: expect_show_ui_total waits for this */
    }
    int result = 0;
    if (fail_view && !strcmp(c->type, "updateViewArea")) {
        result = -6729;
        fail_view = 0;
    } else if (fail_show_ui && !strcmp(c->type, "showUI")) {
        result = -6700;
        fail_show_ui = 0;
    }
    pthread_cond_broadcast(&test_cond);
    pthread_mutex_unlock(&test_lock);
    if (result && saturate_on_reject && !strcmp(c->type, "showUI")) {
        saturate_on_reject = 0;
        fill_urgent_queue();
    }
    if (!result && completion) {
        int status = !strcmp(c->type, "stopUI") && reject_stop_ui ? -6700 : 0;
        if (queue_idr_before_stop_ack && !strcmp(c->type, "stopUI")) {
            /* Recovery races the phone's reply while the worker is still
             * inside SendCommand. Admission is valid until the ACK. */
            queue_idr_before_stop_ack = 0;
            assert(!alt_send_cluster_idr_raw(1, "coordinated-recovery"));
        }
        ((void (*)(int, void *, void *))completion)(status, NULL, ctx);
    }
    return result;
}
static void publish_owner(fake_cf_t *session, uint32_t gen) {
    pthread_mutex_lock(&alt_lock);
    memset(alt_slots, 0, sizeof(alt_slots));
    alt_slots[0].inUse = alt_slots[0].threadCreated = 1;
    alt_slots[0].session = session;
    alt_slots[0].avGeneration = gen;
    g_alt_session = session;
    g_alt_session_gen = gen;
    pthread_mutex_unlock(&alt_lock);
}
/* The old producer passed its session check but has not reached admission.
 * Let the replacement session queue its own stop before the old one arrives. */
static void *reconnect_on_stop(void *p) {
    assert(!strcmp(((fake_cf_t *)p)->type, "stopUI"));
    cf_ret = retain_object;
    publish_owner(g_alt_session, 4);
    alt_command_revoke(3);
    alt_kick_show_ui(4);
    return retain_object(p);
}
static void block_worker(void) {
    fake_cf_t *cmd = make_object();
    snprintf(cmd->type, sizeof(cmd->type), "hold");
    pthread_mutex_lock(&test_lock);
    hold = 1;
    entered = 0;
    pthread_mutex_unlock(&test_lock);
    assert(!alt_send_async_for_gen_key(0, cmd, NULL, NULL, ALT_COMMAND_GENERIC));
    release_object(cmd);
    pthread_mutex_lock(&test_lock);
    while (!entered)
        pthread_cond_wait(&test_cond, &test_lock);
    pthread_mutex_unlock(&test_lock);
}
static void unblock_worker(void) {
    pthread_mutex_lock(&test_lock);
    hold = 0;
    pthread_cond_broadcast(&test_cond);
    pthread_mutex_unlock(&test_lock);
}
static unsigned count_zoom(void) {
    unsigned count = 0;
    for (unsigned i = 0; i < sent_count; ++i)
        if (!strcmp(sent[i].type, "changeMapZoomLevel"))
            ++count;
    return count;
}
static void wait_zooms(unsigned target) {
    struct timespec until;
    alt_deadline_after_ms(&until, 1500);
    pthread_mutex_lock(&test_lock);
    while (count_zoom() < target)
        assert(pthread_cond_timedwait(&test_cond, &test_lock, &until) != ETIMEDOUT);
    pthread_mutex_unlock(&test_lock);
}
static void schedule_state(unsigned kind) {
    if (kind == 0)
        (void)zone_send_mode(1, 2, 250, NULL);
    else if (kind == 1)
        (void)alt_send_cluster_night_mode_seq(1, 1, "fault-test", ++test_night_seq);
    else if (kind == 2)
        (void)alt_show_ui_for_mode(1, 0, "fault-test");
    else
        (void)alt_send_cluster_idr_raw(1, "fault-test");
}
static void assert_preserved(void *previous, unsigned objects) {
    pthread_mutex_lock(&g_alt_cmd_lock);
    assert(g_alt_commands.count == 1 && g_alt_commands.items[0].cmd == previous);
    pthread_mutex_unlock(&g_alt_cmd_lock);
    assert(live_objects == objects);
}
/* Exercise every construction allocation plus required field keys. The real
 * worker is blocked inside SDK send, so pending refs can be inspected safely.
 */
static void state_construction_faults(void) {
    const char *keys[4][8] = {
        {"uuid", "viewAreaIndex", "animationDurationMillis", "adjacentViewAreas", "type", "params",
         NULL},
        {"uuid", "nightMode", "type", "params", NULL},
        {"uuid", "url", "type", "params", NULL},
        {"uuid", "type", "params", NULL}};
    for (unsigned kind = 0; kind < 4; ++kind) {
        schedule_state(kind);
        pthread_mutex_lock(&g_alt_cmd_lock);
        assert(g_alt_commands.count == 1);
        void *previous = g_alt_commands.items[0].cmd;
        pthread_mutex_unlock(&g_alt_cmd_lock);
        unsigned objects = live_objects;
        for (unsigned k = 0; keys[kind][k]; ++k) {
            fail_string = keys[kind][k];
            schedule_state(kind);
            fail_string = NULL;
            assert_preserved(previous, objects);
        }
        const char *numbers[2][3] = {{"viewAreaIndex", "animationDurationMillis", NULL},
                                     {"nightMode", NULL}};
        if (kind < 2)
            for (unsigned k = 0; numbers[kind][k]; ++k) {
                const void *saved_t = cf_bool_true, *saved_f = cf_bool_false;
                if (kind == 1) {
                    /* Exercise the set_i64 fallback fault path for nightMode. */
                    cf_bool_true = cf_bool_false = NULL;
                }
                fail_number = numbers[kind][k];
                schedule_state(kind);
                fail_number = NULL;
                if (kind == 1) {
                    cf_bool_true = saved_t;
                    cf_bool_false = saved_f;
                }
                assert_preserved(previous, objects);
            }
        if (kind == 0) {
            fail_append = 1;
            schedule_state(kind);
            fail_append = 0;
            assert_preserved(previous, objects);
            unsigned ack_before = ack_count;
            uint8_t area[] = {1, 0, 0};
            fail_string = "params";
            zone_on_cmd(0, 0, area, sizeof(area), NULL);
            fail_string = NULL;
            assert_preserved(previous, objects);
            assert(ack_count == ack_before + 1 && acks[ack_before].mode == 1 &&
                   acks[ack_before].status == -6728);
        }
        /* Stop at the first allocation beyond this complete construction. */
        unsigned n;
        for (n = 1; n < 32; ++n) {
            fault_hit = 0;
            fail_allocation_at = (int)n;
            schedule_state(kind);
            fail_allocation_at = 0;
            if (!fault_hit)
                break;
            assert_preserved(previous, objects);
        }
        assert(n < 32);
        alt_cmd_item_t retired[ALT_COMMAND_CAPACITY];
        unsigned count = 0;
        pthread_mutex_lock(&g_alt_cmd_lock);
        while (g_alt_commands.count)
            alt_command_take(&g_alt_commands, 0, &retired[count++]);
        g_alt_commands.urgent_streak = g_alt_commands.normal_streak = 0;
        pthread_mutex_unlock(&g_alt_cmd_lock);
        for (unsigned i = 0; i < count; ++i)
            alt_command_dispose(&retired[i], -1, 0);
    }
}
static unsigned count_show_ui(void) {
    unsigned count = 0;
    for (unsigned i = 0; i < sent_count; ++i)
        if (!strcmp(sent[i].type, "showUI"))
            ++count;
    return count;
}
/* Waits until `target` showUI commands have been sent; returns the URL of the target-th. */
static const char *wait_show_ui(unsigned target) {
    struct timespec until;
    const char *url = "";
    unsigned seen = 0;
    alt_deadline_after_ms(&until, 1500);
    pthread_mutex_lock(&test_lock);
    while (count_show_ui() < target)
        assert(pthread_cond_timedwait(&test_cond, &test_lock, &until) != ETIMEDOUT);
    for (unsigned i = 0; i < sent_count; ++i)
        if (!strcmp(sent[i].type, "showUI") && ++seen == target) {
            url = sent[i].url;
            break;
        }
    pthread_mutex_unlock(&test_lock);
    return url;
}
/* Quiescent point: the worker is parked in the hold command with nothing else
 * queued.  Checks the total number of showUI sent so far (or reports it). */
static void expect_show_ui_total(unsigned expected, unsigned *out) {
    block_worker();
    pthread_mutex_lock(&g_alt_cmd_lock);
    assert(g_alt_commands.count == 0);
    pthread_mutex_unlock(&g_alt_cmd_lock);
    pthread_mutex_lock(&test_lock);
    if (out)
        *out = count_show_ui();
    else
        assert(count_show_ui() == expected);
    pthread_mutex_unlock(&test_lock);
    unblock_worker();
    /* A new block_worker() before the worker has left this hold would park it for
     * good (it would see hold set again), so wait until it is out. */
    pthread_mutex_lock(&test_lock);
    while (entered)
        pthread_cond_wait(&test_cond, &test_lock);
    pthread_mutex_unlock(&test_lock);
}
/* One accepted view-area switch: waits for its success ACK. */
static void switch_zone(int mode) {
    uint8_t area[3] = {(uint8_t)mode, 0, 0};
    struct timespec until;
    unsigned before;
    pthread_mutex_lock(&test_lock);
    before = ack_count;
    pthread_mutex_unlock(&test_lock);
    zone_on_cmd(0, 0, area, 3, NULL);
    alt_deadline_after_ms(&until, 1500);
    pthread_mutex_lock(&test_lock);
    while (ack_count == before)
        assert(pthread_cond_timedwait(&test_cond, &test_lock, &until) != ETIMEDOUT);
    assert(acks[ack_count - 1].mode == mode && acks[ack_count - 1].status == 0);
    pthread_mutex_unlock(&test_lock);
}
static void cluster_url_policy(void) {
    /* Assert protocol values independently of the production URL constants.
     * In particular, maneuverLayout=no means AUTO, not hidden cards. */
    static const struct {
        int layout;
        const char *url;
    } visible[] = {
        {ALT_LAYOUT_LEFT, "maps:/car/instrumentcluster?showETA=yes&maneuverLayout=leftAligned&showSpeedLimit=no"},
        {ALT_LAYOUT_CENTER, "maps:/car/instrumentcluster?showETA=yes&maneuverLayout=topAligned&showSpeedLimit=no"},
        {ALT_LAYOUT_RIGHT, "maps:/car/instrumentcluster?showETA=yes&maneuverLayout=rightAligned&showSpeedLimit=no"}
    };
    const char *hidden = "maps:/car/instrumentcluster/map?showETA=no&maneuverLayout=topAligned&showSpeedLimit=no";
    const int policies[] = {ALT_URL_MODE_MAP_WHEN_RGI, ALT_URL_MODE_CARDS_ALWAYS};
    const int rgi_edges[] = {0, 1, 0};
    const int zones[] = {ALT_ZONE_FULLSCREEN, ALT_ZONE_SPORTSCREEN,
                         ALT_ZONE_CLASSICSCREEN, ALT_ZONE_FULLSCREEN};
    for (unsigned l = 0; l < sizeof(visible) / sizeof(visible[0]); ++l) {
        alt_layout_set(visible[l].layout);
        for (unsigned p = 0; p < sizeof(policies) / sizeof(policies[0]); ++p) {
            alt_url_mode_set(policies[p]);
            for (unsigned r = 0; r < sizeof(rgi_edges) / sizeof(rgi_edges[0]); ++r) {
                alt_rgi_active_set(rgi_edges[r]);
                for (unsigned z = 0; z < sizeof(zones) / sizeof(zones[0]); ++z) {
                    const char *expected = zones[z] == ALT_ZONE_FULLSCREEN
                        ? visible[l].url : visible[1].url;
                    if (policies[p] == ALT_URL_MODE_MAP_WHEN_RGI && rgi_edges[r])
                        expected = hidden;
                    alt_zone_mode_set(zones[z]);
                    assert(!strcmp(alt_cluster_url(), expected));
                    assert(alt_layout_get() == visible[l].layout);
                }
            }
        }
    }
    alt_rgi_active_set(0);
    alt_url_mode_set(ALT_URL_MODE_MAP_WHEN_RGI);
    alt_layout_set(ALT_LAYOUT_RIGHT);
    alt_zone_mode_set(ALT_ZONE_FULLSCREEN);
}

int main(void) {
    alarm(10);
    cluster_url_policy();
    cf_ok = 1;
    alt_enabled = 1;
    alt_syms_ok = 1;
    cf_ret = retain_object;
    cf_rel = release_object;
    cf_str = make_string;
    cf_getcstr = fake_getcstr;
    cf_dictm = make_dict;
    cf_dictset = dict_set;
    cf_dictseti = dict_integer;
    cf_arrm = make_array;
    cf_arrappi64 = array_append;
    dict_keycb = dict_valcb = arr_cb = (void *)1;
    cf_bool_true = &fake_bool_true;
    cf_bool_false = &fake_bool_false;
    sess_sendcmd = send_command;
    fake_cf_t *one = make_object(), *two = make_object();
    one->session = 1;
    two->session = 2;
    publish_owner(one, 1);
    const char *fault_keys[] = {"uuid", "zoomDirection", "type", "params"};
    alt_zoom_dispatch_t fault_dispatch = {.gen = 1, .direction = 1};
    for (unsigned i = 0; i < sizeof(fault_keys) / sizeof(fault_keys[0]); ++i) {
        fail_string = fault_keys[i];
        assert(alt_dispatch_zoom(&fault_dispatch) == -6728);
        assert(!sent_count && live_objects == 2);
    }
    fail_string = NULL;
    fail_number = "zoomDirection";
    assert(alt_dispatch_zoom(&fault_dispatch) == -6728);
    assert(!sent_count && live_objects == 2);
    fail_number = NULL;
    assert(alt_command_env_ms("ALTSCREEN_ZOOM_INTERVAL_MS", 50, 20, 100) == 50000);
    setenv("ALTSCREEN_ZOOM_INTERVAL_MS", "invalid", 1);
    assert(alt_command_env_ms("ALTSCREEN_ZOOM_INTERVAL_MS", 50, 20, 100) == 50000);
    unsetenv("ALTSCREEN_ZOOM_INTERVAL_MS");
    block_worker();
    state_construction_faults();
    unsigned ack_base = ack_count;
    uint8_t steps = 8;
    zoom_on_cmd(0, 0, &steps, 1, NULL);
    for (int i = 0; i < 3; ++i)
        assert(!alt_send_cluster_night_mode_seq(1, i == 2, "test", ++test_night_seq));
    for (int i = 1; i <= 3; ++i) {
        uint8_t area[3] = {(uint8_t)(i % 3), 250, 0};
        zone_on_cmd(0, 0, area, 3, NULL);
    }
    assert(!alt_send_cluster_idr_raw(1, "test"));
    assert(!alt_show_ui_for_mode(1, 0, "test"));
    pthread_mutex_lock(&test_lock);
    assert(ack_count == ack_base + 2 && acks[ack_base].status == ALT_CMD_SUPERSEDED &&
           acks[ack_base + 1].status == ALT_CMD_SUPERSEDED);
    pthread_mutex_unlock(&test_lock);
    pthread_mutex_lock(&g_alt_cmd_lock);
    assert(g_alt_commands.count == 4 && g_alt_commands.zoom_steps == 8);
    pthread_mutex_unlock(&g_alt_cmd_lock);
    unblock_worker();
    wait_zooms(2);
    pthread_mutex_lock(&test_lock);
    assert(!strcmp(sent[1].type, "forceKeyFrame"));
    assert(!strcmp(sent[2].type, "updateViewArea") && sent[2].value == 0);
    uint64_t previous = 0;
    unsigned night = 0;
    for (unsigned i = 0; i < sent_count; ++i) {
        if (!strcmp(sent[i].type, "setNightMode")) {
            ++night;
            assert(sent[i].value == 1);
        }
        if (!strcmp(sent[i].type, "changeMapZoomLevel")) {
            if (previous)
                assert(sent[i].time - previous >= 49000u);
            previous = sent[i].time;
        }
    }
    assert(night == 1);
    unsigned before = count_zoom();
    pthread_mutex_unlock(&test_lock);
    steps = (uint8_t)-1;
    zoom_on_cmd(0, 0, &steps, 1, NULL);
    wait_zooms(before + 1);
    pthread_mutex_lock(&test_lock);
    for (unsigned i = sent_count; i-- > 0;)
        if (!strcmp(sent[i].type, "changeMapZoomLevel")) {
            assert(sent[i].value == 0);
            break;
        }
    pthread_mutex_unlock(&test_lock);
    /* An SDK failure has no completion; the worker must publish one error ACK. */
    pthread_mutex_lock(&test_lock);
    fail_view = 1;
    unsigned ack_before = ack_count;
    pthread_mutex_unlock(&test_lock);
    uint8_t failed_area[3] = {1, 0, 0};
    zone_on_cmd(0, 0, failed_area, 3, NULL);
    struct timespec until;
    alt_deadline_after_ms(&until, 1500);
    pthread_mutex_lock(&test_lock);
    while (ack_count == ack_before)
        assert(pthread_cond_timedwait(&test_cond, &test_lock, &until) != ETIMEDOUT);
    assert(acks[ack_count - 1].mode == 1 && acks[ack_count - 1].status == -6729);
    pthread_mutex_unlock(&test_lock);
    /* suggestUI control command interception and showUI dispatch. */
    {
        fake_cf_t *cmd_other = make_string(NULL, "updateFeedback", 0);
        fake_cf_t *cmd_suggest = make_string(NULL, "suggestUI", 0);
        void *resp_ptr = (void *)0xdeadbeef;
        hook_control_ctx_t ctrl = {0};

        ctrl.session = one;
        ctrl.command = cmd_other;
        ctrl.response_out = &resp_ptr;
        alt_on_control(&ctrl);
        assert(!ctrl.handled && resp_ptr == (void *)0xdeadbeef);

        /* Uncommitted session two: suggestUI is claimed/acked, no showUI queued. */
        memset(&ctrl, 0, sizeof(ctrl));
        resp_ptr = (void *)0xdeadbeef;
        ctrl.session = two;
        ctrl.command = cmd_suggest;
        ctrl.response_out = &resp_ptr;
        block_worker();
        alt_on_control(&ctrl);
        assert(ctrl.handled && ctrl.result == 0 && resp_ptr == NULL);
        pthread_mutex_lock(&g_alt_cmd_lock);
        assert(g_alt_commands.count == 0);
        pthread_mutex_unlock(&g_alt_cmd_lock);

        /* Active session one: suggestUI claims/acks and queues showUI with current RGI URL. */
        alt_rgi_active_set(1);
        memset(&ctrl, 0, sizeof(ctrl));
        resp_ptr = (void *)0xdeadbeef;
        ctrl.session = one;
        ctrl.command = cmd_suggest;
        ctrl.response_out = &resp_ptr;
        alt_on_control(&ctrl);
        assert(ctrl.handled && ctrl.result == 0 && resp_ptr == NULL);
        pthread_mutex_lock(&g_alt_cmd_lock);
        assert(g_alt_commands.count == 1 &&
               g_alt_commands.items[0].key == ALT_COMMAND_SHOW_UI);
        pthread_mutex_unlock(&g_alt_cmd_lock);
        unblock_worker();

        alt_deadline_after_ms(&until, 1500);
        pthread_mutex_lock(&test_lock);
        for (;;) {
            int found = 0;
            for (unsigned i = 0; i < sent_count; ++i) {
                if (!strcmp(sent[i].type, "showUI") &&
                    !strcmp(sent[i].url, "maps:/car/instrumentcluster/map?showETA=no&maneuverLayout=topAligned&showSpeedLimit=no")) {
                    found = 1;
                    break;
                }
            }
            if (found)
                break;
            assert(pthread_cond_timedwait(&test_cond, &test_lock, &until) != ETIMEDOUT);
        }
        pthread_mutex_unlock(&test_lock);
        alt_rgi_active_set(0);
        release_object(cmd_other);
        release_object(cmd_suggest);
    }
    /* View-area switches and showUI (#212).
     * Fullscreen safeArea is strictly right-of-centre so iOS's automatic layout
     * is deterministically Right (3) on both LHD and RHD cars.  When fullscreen
     * wants a non-automatic card position (Center or Left), showUI primes Right
     * first and chains the wanted URL on ACK so CarPlaySupport mutates the
     * automatic layout object in place and keeps showETAWithTurnCard=1.
     * Right (already automatic), Sport/Classic (topAligned = automatic), map-only
     * RGI, and failed switches do not run the two-step prime. */
    {
        const char *off_center = "maps:/car/instrumentcluster?showETA=yes&maneuverLayout=topAligned&showSpeedLimit=no";
        const char *off_left = "maps:/car/instrumentcluster?showETA=yes&maneuverLayout=leftAligned&showSpeedLimit=no";
        const char *off_right = "maps:/car/instrumentcluster?showETA=yes&maneuverLayout=rightAligned&showSpeedLimit=no";
        const char *map_center = "maps:/car/instrumentcluster/map?showETA=no&maneuverLayout=topAligned&showSpeedLimit=no";
        unsigned shown;
        /* Fullscreen safeArea strictly right-of-centre (#212) and distinct from Classic/Sport (#119) */
        assert(2 * FULL_SAFE_X + FULL_SAFE_W > CLUSTER_W);
        assert(2 * BALANCED_FULL_SAFE_X + BALANCED_FULL_SAFE_W > BALANCED_W);
        assert(2 * COMPACT_FULL_SAFE_X + COMPACT_FULL_SAFE_W > COMPACT_W);
        assert(2 * CLASSICSCREEN_SAFE_X + CLASSICSCREEN_SAFE_W != 2 * FULL_SAFE_X + FULL_SAFE_W);
        assert(2 * SMALLSCREEN_SAFE_X + SMALLSCREEN_SAFE_W != 2 * FULL_SAFE_X + FULL_SAFE_W);
        assert(CLASSICSCREEN_SAFE_X == 538 && CLASSICSCREEN_SAFE_W == 360);

        /* /info initialURL primes Right when Fullscreen wants Center or Left. */
        alt_layout_set(ALT_LAYOUT_CENTER);
        assert(!strcmp(alt_cluster_initial_url(ALT_ZONE_FULLSCREEN), off_right));
        assert(!strcmp(alt_cluster_initial_url(ALT_ZONE_CLASSICSCREEN), off_center));
        alt_layout_set(ALT_LAYOUT_LEFT);
        assert(!strcmp(alt_cluster_initial_url(ALT_ZONE_FULLSCREEN), off_right));
        assert(!strcmp(alt_cluster_initial_url(ALT_ZONE_SPORTSCREEN), off_center));
        alt_layout_set(ALT_LAYOUT_RIGHT);
        assert(!strcmp(alt_cluster_initial_url(ALT_ZONE_FULLSCREEN), off_right));

        expect_show_ui_total(0, &shown); /* quiescent: nothing pending */
        alt_layout_set(ALT_LAYOUT_CENTER);
        /* Current mode is SPORTSCREEN (from failed_area above): topAligned is automatic, single showUI. */
        assert(alt_zone_mode_get() == ALT_ZONE_SPORTSCREEN);
        assert(!alt_show_ui_for_mode(1, alt_zone_mode_get(), "test"));
        assert(!strcmp(wait_show_ui(++shown), off_center));

        /* Classic/Sport keep Center with no extra showUI; entering Fullscreen re-primes Right->Center. */
        switch_zone(ALT_ZONE_CLASSICSCREEN);
        expect_show_ui_total(shown, NULL);
        switch_zone(ALT_ZONE_FULLSCREEN);
        assert(!strcmp(wait_show_ui(++shown), off_right));
        assert(!strcmp(wait_show_ui(++shown), off_center));
        switch_zone(ALT_ZONE_SPORTSCREEN);
        expect_show_ui_total(shown, NULL);
        switch_zone(ALT_ZONE_FULLSCREEN);
        assert(!strcmp(wait_show_ui(++shown), off_right));
        assert(!strcmp(wait_show_ui(++shown), off_center));

        /* map only (cards hidden during guidance): one URL for every zone and layout */
        alt_rgi_active_set(1);
        assert(!alt_show_ui_for_mode(1, alt_zone_mode_get(), "test"));
        assert(!strcmp(wait_show_ui(++shown), map_center));
        switch_zone(ALT_ZONE_CLASSICSCREEN);
        switch_zone(ALT_ZONE_FULLSCREEN);
        expect_show_ui_total(shown, NULL);
        alt_rgi_active_set(0);
        assert(!alt_show_ui_for_mode(1, alt_zone_mode_get(), "test"));
        assert(!strcmp(wait_show_ui(++shown), off_right));
        assert(!strcmp(wait_show_ui(++shown), off_center));

        /* a failed switch sends no showUI */
        {
            uint8_t area[3] = {ALT_ZONE_CLASSICSCREEN, 0, 0};
            unsigned failed_before;
            pthread_mutex_lock(&test_lock);
            fail_view = 1;
            failed_before = ack_count;
            pthread_mutex_unlock(&test_lock);
            zone_on_cmd(0, 0, area, 3, NULL);
            alt_deadline_after_ms(&until, 1500);
            pthread_mutex_lock(&test_lock);
            while (ack_count == failed_before)
                assert(pthread_cond_timedwait(&test_cond, &test_lock, &until) != ETIMEDOUT);
            assert(acks[ack_count - 1].mode == ALT_ZONE_CLASSICSCREEN &&
                   acks[ack_count - 1].status == -6729);
            fail_view = 0;
            pthread_mutex_unlock(&test_lock);
            expect_show_ui_total(shown, NULL);
            switch_zone(ALT_ZONE_FULLSCREEN);
            assert(!strcmp(wait_show_ui(++shown), off_right));
            assert(!strcmp(wait_show_ui(++shown), off_center));
        }

        /* Left in Fullscreen primes Right->Left; Classic sends Center; back to Fullscreen primes Right->Left. */
        alt_layout_set(ALT_LAYOUT_LEFT);
        assert(!alt_show_ui_for_mode(1, alt_zone_mode_get(), "test"));
        assert(!strcmp(wait_show_ui(++shown), off_right));
        assert(!strcmp(wait_show_ui(++shown), off_left));
        switch_zone(ALT_ZONE_CLASSICSCREEN);
        assert(!strcmp(wait_show_ui(++shown), off_center));
        switch_zone(ALT_ZONE_FULLSCREEN);
        assert(!strcmp(wait_show_ui(++shown), off_right));
        assert(!strcmp(wait_show_ui(++shown), off_left));
        expect_show_ui_total(shown, NULL);

        /* Right is already automatic in Fullscreen: single showUI each way, no prime. */
        alt_layout_set(ALT_LAYOUT_RIGHT);
        assert(!alt_show_ui_for_mode(1, alt_zone_mode_get(), "test"));
        assert(!strcmp(wait_show_ui(++shown), off_right));
        switch_zone(ALT_ZONE_CLASSICSCREEN);
        assert(!strcmp(wait_show_ui(++shown), off_center));
        switch_zone(ALT_ZONE_FULLSCREEN);
        assert(!strcmp(wait_show_ui(++shown), off_right));
        expect_show_ui_total(shown, NULL);

        /* P2 #6: Overlapping trigger while Step 1 Right is queued must NOT send
         * premature Left before ACK; only Right -> Left after ACK.
         * First settle on Center so accepted_url != Right (prime is actually needed). */
        alt_layout_set(ALT_LAYOUT_CENTER);
        assert(!alt_show_ui_for_mode(1, ALT_ZONE_FULLSCREEN, "layout"));
        assert(!strcmp(wait_show_ui(++shown), off_center));
        expect_show_ui_total(shown, NULL);
        alt_layout_set(ALT_LAYOUT_LEFT);
        block_worker();
        assert(!alt_show_ui_for_mode(1, ALT_ZONE_FULLSCREEN, "first-IDR"));
        assert(!alt_show_ui_for_mode(1, ALT_ZONE_FULLSCREEN, "first-IDR"));
        unblock_worker();
        assert(!strcmp(wait_show_ui(++shown), off_right));
        assert(!strcmp(wait_show_ui(++shown), off_left));
        expect_show_ui_total(shown, NULL);

        /* P2 #6: Failed Step 1 prime must fall back directly to Left once (never strand Right). */
        alt_layout_set(ALT_LAYOUT_CENTER);
        pthread_mutex_lock(&test_lock);
        fail_show_ui = 1;
        pthread_mutex_unlock(&test_lock);
        assert(!alt_show_ui_for_mode(1, ALT_ZONE_FULLSCREEN, "viewArea-ack"));
        assert(!strcmp(wait_show_ui(++shown), off_right)); /* failed attempt */
        assert(!strcmp(wait_show_ui(++shown), off_center)); /* fallback */
        expect_show_ui_total(shown, NULL);

        /* P2 #7: Newer RGI /map intent supersedes queued prime and rejects stale follow-up seq. */
        alt_layout_set(ALT_LAYOUT_LEFT);
        block_worker();
        uint64_t stale_seq = alt_ui_intent_get();
        assert(!alt_show_ui_for_mode(1, ALT_ZONE_FULLSCREEN, "viewArea-ack"));
        alt_rgi_active_set(1);
        assert(!alt_show_ui_for_mode(1, ALT_ZONE_FULLSCREEN, "rgi"));
        /* Stale follow-up built before the RGI edge is rejected at queue admission. */
        assert(alt_show_ui_url(1, ALT_ZONE_FULLSCREEN, off_left, "stale-followup", 0, stale_seq) == ALT_CMD_SUPERSEDED);
        unblock_worker();
        assert(!strcmp(wait_show_ui(++shown), map_center));
        expect_show_ui_total(shown, NULL);
        alt_rgi_active_set(0);

        /* Round 2 P2: Replaying identical layout/url_mode/rgi/zone must NOT bump intent_seq
         * or cancel an in-flight Step 1 prime. */
        alt_layout_set(ALT_LAYOUT_CENTER);
        assert(!alt_show_ui_for_mode(1, ALT_ZONE_FULLSCREEN, "layout"));
        assert(!strcmp(wait_show_ui(++shown), off_right));
        assert(!strcmp(wait_show_ui(++shown), off_center));
        expect_show_ui_total(shown, NULL);
        alt_layout_set(ALT_LAYOUT_LEFT);
        block_worker();
        uint64_t seq_before = alt_ui_intent_get();
        assert(!alt_show_ui_for_mode(1, ALT_ZONE_FULLSCREEN, "layout"));
        alt_layout_set(ALT_LAYOUT_LEFT);
        alt_url_mode_set(alt_url_mode_get());
        alt_rgi_active_set(0);
        alt_zone_mode_set(ALT_ZONE_FULLSCREEN);
        assert(alt_ui_intent_get() == seq_before);
        /* Overlapping suggestUI while Step 1 prime is pending must coalesce (no duplicate Right). */
        assert(!alt_show_ui_for_mode(1, ALT_ZONE_FULLSCREEN, "suggestUI"));
        unblock_worker();
        assert(!strcmp(wait_show_ui(++shown), off_right));
        assert(!strcmp(wait_show_ui(++shown), off_left));
        expect_show_ui_total(shown, NULL);

        /* Round 2 P2: Zone change advances queue watermark even without enqueuing a new showUI,
         * rejecting an older fullscreen Right prime built before the zone change. */
        switch_zone(ALT_ZONE_CLASSICSCREEN);
        assert(!strcmp(wait_show_ui(++shown), off_center));
        expect_show_ui_total(shown, NULL);
        alt_zone_mode_set(ALT_ZONE_FULLSCREEN);
        uint64_t old_full_seq = alt_ui_intent_get();
        alt_zone_mode_set(ALT_ZONE_CLASSICSCREEN);
        assert(alt_show_ui_url(1, ALT_ZONE_FULLSCREEN, off_right, "stale-prime", 1, old_full_seq) == ALT_CMD_SUPERSEDED);
        expect_show_ui_total(shown, NULL);
        switch_zone(ALT_ZONE_FULLSCREEN);
        assert(!strcmp(wait_show_ui(++shown), off_right));
        assert(!strcmp(wait_show_ui(++shown), off_left));
        expect_show_ui_total(shown, NULL);
    }
    /* Fct44 pauses only the cluster. A layout change must neither evict a
     * queued stop nor re-open the map while the other tab is visible. */
    {
        uint8_t off = 0, on = 1, bad = 2;
        unsigned shown, start;
        expect_show_ui_total(0, &shown);
        setenv("ALTSCREEN_PAUSE_HIDDEN", "0", 1);
        map_visible_on_cmd(0, 0, &off, 1, NULL);
        setenv("ALTSCREEN_PAUSE_HIDDEN", "1", 1);
        map_visible_on_cmd(0, 0, &bad, 1, NULL);
        map_visible_on_cmd(0, 0, &off, 0, NULL);
        assert(!g_alt_map_hidden);

        /* Reject the Right prime. Fail its Left fallback by either an
         * allocation failure or a full queue. Neither has a completion.
         * One visible report must still recover with a single bounded retry. */
        for (int full = 0; full <= 1; ++full) {
            map_visible_on_cmd(0, 0, &off, 1, NULL);
            expect_show_ui_total(shown, NULL);
            assert(altav_keyframes_paused(1));
            block_worker();
            map_visible_on_cmd(0, 0, &on, 1, NULL);
            fail_show_ui = 1;
            fault_hit = 0;
            fail_allocation_at = !full;
            saturate_on_reject = full;
            unblock_worker();
            assert(!strcmp(wait_show_ui(++shown), ALT_CLUSTER_URL_RGI_OFF_RIGHT));
            assert(!strcmp(wait_show_ui(++shown), ALT_CLUSTER_URL_RGI_OFF_RIGHT));
            assert(!strcmp(wait_show_ui(++shown), ALT_CLUSTER_URL_RGI_OFF_LEFT));
            expect_show_ui_total(shown, NULL);
            assert((full ? !saturate_on_reject : fault_hit) && g_alt_resume_retried && !g_alt_resume_gen);
        }

        start = sent_count;
        block_worker();
        assert(!alt_show_ui_for_mode(1, ALT_ZONE_FULLSCREEN, "suggestUI"));
        map_visible_on_cmd(0, 0, &off, 1, NULL);
        map_visible_on_cmd(0, 0, &off, 1, NULL);
        alt_rgi_active_set(1);
        alt_kick_show_ui(1);
        assert(!alt_show_ui_for_mode(1, ALT_ZONE_FULLSCREEN, "suggestUI"));
        assert(!altav_keyframes_paused(1));
        queue_idr_before_stop_ack = 1;
        unblock_worker();
        pthread_mutex_lock(&test_lock);
        while (entered) pthread_cond_wait(&test_cond, &test_lock);
        pthread_mutex_unlock(&test_lock);
        expect_show_ui_total(shown, NULL);
        unsigned stops = 0;
        for (unsigned i = start; i < sent_count; ++i) {
            if (!strcmp(sent[i].type, "stopUI")) ++stops;
            assert(strcmp(sent[i].type, "forceKeyFrame"));
        }
        assert(stops == 1 && !queue_idr_before_stop_ack);
        assert(altav_keyframes_paused(1));
        assert(alt_send_cluster_idr_raw(1, "coordinated-recovery") == ALT_CMD_SUPERSEDED);
        map_visible_on_cmd(0, 0, &on, 1, NULL);
        map_visible_on_cmd(0, 0, &on, 1, NULL);
        assert(!strcmp(wait_show_ui(++shown), ALT_CLUSTER_URL_RGI_ON));
        expect_show_ui_total(shown, NULL);
        assert(!g_alt_resume_gen);
        unsigned idrs = 0;
        for (unsigned i = start; i < sent_count; ++i)
            if (!strcmp(sent[i].type, "forceKeyFrame")) ++idrs;
        assert(idrs == 1);
        /* Leaving and returning while the SDK is busy retires the queued
         * stop. Refuse the first resume and expect one bounded retry. */
        block_worker();
        start = sent_count;
        map_visible_on_cmd(0, 0, &off, 1, NULL);
        map_visible_on_cmd(0, 0, &on, 1, NULL);
        fail_show_ui = 1;
        unblock_worker();
        shown += 2;
        assert(!strcmp(wait_show_ui(shown), ALT_CLUSTER_URL_RGI_ON));
        expect_show_ui_total(shown, NULL);
        assert(!g_alt_resume_gen && g_alt_resume_retried);
        for (unsigned i = start; i < sent_count; ++i)
            assert(strcmp(sent[i].type, "stopUI"));

        /* A rejected stop must not suppress recovery or block a new report.
         * A stale ACK cannot confirm a later pause. */
        reject_stop_ui = 1;
        map_visible_on_cmd(0, 0, &off, 1, NULL);
        expect_show_ui_total(shown, NULL);
        uint32_t rejected = g_alt_stop_token;
        assert(!g_alt_stop_gen && !altav_keyframes_paused(1));
        assert(!alt_send_cluster_idr_raw(1, "coordinated-recovery"));
        reject_stop_ui = 0;
        block_worker();
        map_visible_on_cmd(0, 0, &off, 1, NULL);
        alt_stopui_done(0, NULL, (void *)(uintptr_t)rejected);
        assert(!altav_keyframes_paused(1));
        unblock_worker();
        pthread_mutex_lock(&test_lock);
        while (entered) pthread_cond_wait(&test_cond, &test_lock);
        pthread_mutex_unlock(&test_lock);
        expect_show_ui_total(shown, NULL);
        assert(altav_keyframes_paused(1));
        /* A failed builder never receives a completion. After one bounded
         * retry an identical LVDS Status can safely wake the map. */
        fail_string = "url";
        map_visible_on_cmd(0, 0, &on, 1, NULL);
        assert(g_alt_resume_failed);
        fail_string = NULL;
        map_visible_on_cmd(0, 0, &on, 1, NULL);
        assert(!strcmp(wait_show_ui(++shown), ALT_CLUSTER_URL_RGI_ON));
        expect_show_ui_total(shown, NULL);
        assert(!g_alt_resume_gen);
        /* Saturate all urgent slots after a successful stop. A single
         * visible report must suffice once the SDK starts draining. */
        map_visible_on_cmd(0, 0, &off, 1, NULL);
        expect_show_ui_total(shown, NULL);
        block_worker();
        fill_urgent_queue();
        map_visible_on_cmd(0, 0, &on, 1, NULL);
        assert(g_alt_resume_deferred);
        unblock_worker();
        assert(!strcmp(wait_show_ui(++shown), ALT_CLUSTER_URL_RGI_ON));
        expect_show_ui_total(shown, NULL);
        assert(!g_alt_resume_gen);
        /* A zone switch can evict a queued resume even when both modes have
         * the same RGI URL. The URL accepted before stopUI is no longer live. */
        for (int rejected = 0; rejected <= 1; ++rejected) {
            uint8_t zone[3] = {rejected ? ALT_ZONE_FULLSCREEN : ALT_ZONE_SPORTSCREEN, 0, 0};
            map_visible_on_cmd(0, 0, &off, 1, NULL);
            expect_show_ui_total(shown, NULL);
            assert(altav_keyframes_paused(1));
            block_worker();
            map_visible_on_cmd(0, 0, &on, 1, NULL);
            fail_view = rejected;
            zone_on_cmd(0, 0, zone, sizeof(zone), NULL);
            unblock_worker();
            assert(!strcmp(wait_show_ui(++shown), ALT_CLUSTER_URL_RGI_ON));
            expect_show_ui_total(shown, NULL);
            assert(!g_alt_resume_gen);
        }
        /* RGI and layout changes retire a queued resume too. A synchronous
         * build failure has no ACK to arm recovery. Include a late first CFG. */
        for (int edge = 0; edge < 3; ++edge) {
            uint8_t cfg[] = {1, ALT_URL_MODE_MAP_WHEN_RGI,
                             edge == 1 ? ALT_LAYOUT_RIGHT : ALT_LAYOUT_LEFT, 0, 0};
            map_visible_on_cmd(0, 0, &off, 1, NULL);
            expect_show_ui_total(shown, NULL);
            assert(altav_keyframes_paused(1));
            if (!edge) alt_rgi_active_set(0);
            block_worker();
            map_visible_on_cmd(0, 0, &on, 1, NULL);
            fail_string = "url";
            if (!edge) rgi_on_cmd(0, 0, &on, 1, NULL);
            else cfg_on_cmd(0, 0, cfg, sizeof(cfg), NULL);
            fail_string = NULL;
            assert(g_alt_resume_failed);
            map_visible_on_cmd(0, 0, &on, 1, NULL);
            unblock_worker();
            assert(!strcmp(wait_show_ui(++shown), ALT_CLUSTER_URL_RGI_ON));
            expect_show_ui_total(shown, NULL);
            assert(!g_alt_resume_gen);
        }
        alt_rgi_active_set(0);
        unsetenv("ALTSCREEN_PAUSE_HIDDEN");
    }
    /* Concurrent rapid area changes exercise real completion/state reads. */
    for (unsigned i = 0; i < 24; ++i) {
        uint8_t area[3] = {(uint8_t)(i % 3), 0, 0};
        zone_on_cmd(0, 0, area, 3, NULL);
    }
    /* A blocked old SDK call retains its session; queued work/zoom is revoked. */
    block_worker();
    steps = 8;
    zoom_on_cmd(0, 0, &steps, 1, NULL);
    assert(!alt_send_cluster_night_mode_seq(1, 0, "old", ++test_night_seq));
    publish_owner(two, 2);
    alt_command_revoke(1);
    steps = 1;
    zoom_on_cmd(0, 0, &steps, 1, NULL);
    pthread_mutex_lock(&test_lock);
    before = count_zoom();
    unsigned boundary = sent_count;
    pthread_mutex_unlock(&test_lock);
    unblock_worker();
    wait_zooms(before + 1);
    {
        /* A tab report can precede a session. A hidden start must use the
         * new generation, even when the previous generation was paused. */
        uint8_t off = 0, on = 1;
        unsigned shown, start;
        expect_show_ui_total(0, &shown);
        start = sent_count;
        setenv("ALTSCREEN_PAUSE_HIDDEN", "1", 1);
        map_visible_on_cmd(0, 0, &off, 1, NULL);
        expect_show_ui_total(shown, NULL);
        assert(!strcmp(sent[start].type, "stopUI") && sent[start].session == 2);
        publish_owner(NULL, 0);
        alt_command_revoke(2);
        map_visible_on_cmd(0, 0, &on, 1, NULL);
        map_visible_on_cmd(0, 0, &off, 1, NULL);
        /* A visible report snapshots no owner, then the new first IDR
         * stops its scene before the report can commit its tab state. */
        uint32_t observed = alt_generation_for_session(NULL);
        assert(!observed);
        publish_owner(two, 3);
        start = sent_count;
        alt_kick_show_ui(3);
        expect_show_ui_total(shown, NULL);
        assert(!strcmp(sent[start].type, "stopUI") && g_alt_stop_gen == 3);
        block_worker();
        cf_ret = reconnect_on_stop;
        assert(alt_ship(3, "stopUI", alt_params_new(1)) == kUnsupportedErr);
        assert(g_alt_stop_gen == 4 && !altav_keyframes_paused(4));
        unblock_worker();
        pthread_mutex_lock(&test_lock);
        while (entered) pthread_cond_wait(&test_cond, &test_lock);
        pthread_mutex_unlock(&test_lock);
        expect_show_ui_total(shown, NULL);
        assert(altav_keyframes_paused(4));
        alt_layout_set(ALT_LAYOUT_RIGHT);
        /* Last rapid area change selected classic. Its cards stay centered
         * regardless of the fullscreen preference. */
        assert(alt_zone_mode_get() == ALT_ZONE_CLASSICSCREEN);
        alt_map_visibility_set(0, observed);
        assert(!strcmp(wait_show_ui(++shown), ALT_CLUSTER_URL_RGI_OFF_CENTER));
        expect_show_ui_total(shown, NULL);
        unsetenv("ALTSCREEN_PAUSE_HIDDEN");
    }
    alt_command_worker_shutdown();
    pthread_mutex_lock(&test_lock);
    for (unsigned i = boundary; i < sent_count; ++i)
        assert(sent[i].session == 2);
    pthread_mutex_unlock(&test_lock);
    publish_owner(NULL, 0);
    release_object(one);
    release_object(two);
    assert(!__sync_add_and_fetch(&live_objects, 0));
    puts("altscreen_command_worker_test: real worker priority, latest view/night "
         "state, "
         "canceled/actual ACK, pacing/reversal, generation fencing, unlocked "
         "callbacks and "
         "balanced CF ownership PASS");
    return 0;
}
