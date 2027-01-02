/* /info night seeding (issue #40), CFBoolean encoding for AirPlaySender display
 * flags (issue #166), cf_init() matched-pair dereference, advert_lock
 * serialization, AirPlayReceiverSessionSetNightMode, and sequenced first-IDR sync. */
#define ENABLE_LOGGING 0
#include "../hook/framework/common.h"
static void *test_dlsym(void *handle, const char *symbol);
#define dlsym test_dlsym
#include "../hook/altscreen/altscreen_hook.c"
#define alt_active_geom() alt_geom_for_scale(alt_scale_get())
#define build_cluster_dict(n, z) build_cluster_dict_cfg((n), (z), alt_map_view_get(), alt_scale_get())
#undef dlsym
#include <assert.h>
#include <limits.h>

/* Fail-closed leaves so GCC/Clang ASan+UBSan+TSan link without linker GC. */
int altav_async_start(void (*failed)(uint32_t, void *), void *context) {
    (void)failed; (void)context;
    assert(!"unexpected forwarding worker start");
    return -1;
}
hook_result_t bus_on(uint16_t type, bus_handler_t handler, void *ctx) {
    (void)type; (void)handler; (void)ctx;
    assert(!"unexpected bus registration");
    return -1;
}
hook_result_t bus_send(uint16_t type, uint8_t flags, const uint8_t *payload, uint32_t len) {
    (void)type; (void)flags; (void)payload; (void)len;
    assert(!"unexpected bus send");
    return -1;
}
void altav_shutdown(void) { assert(!"unexpected forwarding shutdown"); }
int altav_claim(uint32_t gen) {
    (void)gen;
    assert(!"unexpected receiver claim");
    return 0;
}
int altav_is_owner(uint32_t gen) {
    (void)gen;
    assert(!"unexpected receiver owner check");
    return 0;
}
int altav_enqueue_config(uint32_t gen, const uint8_t *config, uint32_t len) {
    (void)gen; (void)config; (void)len;
    assert(!"unexpected receiver config");
    return -1;
}
int altav_enqueue_owned(uint32_t gen, uint8_t **data, uint32_t *capacity,
                        const alt_avcc_frame_t *info, const alt_frame_meta_t *meta) {
    (void)gen; (void)data; (void)capacity; (void)info; (void)meta;
    assert(!"unexpected receiver frame");
    return -1;
}
int altav_take_failure(uint32_t gen) {
    (void)gen;
    assert(!"unexpected receiver failure check");
    return 0;
}
void altav_note_input_loss(uint32_t gen) {
    (void)gen;
    assert(!"unexpected receiver input loss");
}
void altav_shutdown_if_owner(uint32_t gen) {
    (void)gen;
    assert(!"unexpected receiver owner shutdown");
}
uint8_t *hook_identify_grow(hook_context_t *ctx, size_t len, size_t new_len, size_t *out_cap) {
    (void)ctx; (void)len; (void)new_len; (void)out_cap;
    assert(!"unexpected identify grow");
    return NULL;
}
int altav_keyframe_permit(uint32_t gen, unsigned kind) {
    (void)gen; (void)kind;
    return 0;
}

static int b_true_tag, b_false_tag, cf_true_tag, cf_false_tag, cb_arr_tag, cb_dk_tag, cb_dv_tag;
static const void *const MOCK_TRUE = &b_true_tag;
static const void *const MOCK_FALSE = &b_false_tag;
static const void *const CF_MOCK_TRUE = &cf_true_tag;
static const void *const CF_MOCK_FALSE = &cf_false_tag;
static const void *g_cfl_true_slot = &b_true_tag;
static const void *g_cfl_false_slot = &b_false_tag;
static const void *g_cf_true_slot = &cf_true_tag;
static const void *g_cf_false_slot = &cf_false_tag;
static const void *g_null_slot = NULL;
enum {
    BOOL_SYM_CFL = 0,
    BOOL_SYM_CF = 1,
    BOOL_SYM_NONE = 2,
    BOOL_SYM_MIXED = 3,
    BOOL_SYM_NULL_DEREF = 4,
    BOOL_SYM_BOTH = 5,
    BOOL_SYM_NULL_DEREF_WITH_CF = 6
};
static int g_bool_sym_mode = BOOL_SYM_CFL;

#define MAX_CHILDREN 16
#define MAX_I64 16
typedef struct mock_dict {
    int refcnt;
    const char *type;
    const char *uuid;
    struct mock_dict *params;
    const void *night_val;
    int has_night;
    const char *child_keys[MAX_CHILDREN];
    void *child_vals[MAX_CHILDREN];
    int child_count;
    const char *i64_keys[MAX_I64];
    int64_t i64_vals[MAX_I64];
    int i64_count;
} mock_dict_t;

typedef struct {
    int refcnt;
    int count;
    const void *items[8];
} mock_arr_t;

#define MAX_DICTS 8192
static mock_dict_t g_dicts[MAX_DICTS];
static unsigned g_dict_next;
static int g_live_dicts;

#define MAX_ARRS 512
static mock_arr_t g_arrs[MAX_ARRS];
static unsigned g_arr_next;

static int is_mock_dict(const void *p)
{
    uintptr_t u = (uintptr_t)p;
    return u >= (uintptr_t)&g_dicts[0] && u < (uintptr_t)&g_dicts[MAX_DICTS];
}

static int is_mock_arr(const void *p)
{
    uintptr_t u = (uintptr_t)p;
    return u >= (uintptr_t)&g_arrs[0] && u < (uintptr_t)&g_arrs[MAX_ARRS];
}

static int live_dicts_get(void)
{
    return __atomic_load_n(&g_live_dicts, __ATOMIC_ACQUIRE);
}

typedef struct {
    void *dict;
    const void *val;
    int count;
} rec_val_t;

/* Leaf test-only lock for mock recorders (never calls into altscreen_hook.c). */
static pthread_mutex_t g_rec_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_info_night;
static int64_t g_written_i64 = -1;
static int g_i64_bool_calls;
static int g_fail_str;
static const char *g_fail_str_key;
static int g_check_advert_lock_on_geti64;
static int g_geti64_saw_advert_locked;
static rec_val_t g_rec_night, g_rec_corner, g_rec_limited;
static rec_val_t g_rec_night_hist[16];
static int g_rec_night_hist_n;
static const mock_arr_t *g_cluster_props;
static int g_fail_arrappc_at = -1;
static int g_arrappc_calls;
static int g_sync_flips_left;
static uint32_t g_sync_supersede_gen;
static int g_sync_supersede_extra;
static int g_real_calls;
static int g_real_last_night = -1;
static int g_real_rc;
static void *const g_mock_session = (void *)0x200;
static void *const g_stale_session = (void *)0x201;

typedef struct {
    void *session;
    const char *type;
    const char *uuid;
    const void *night_val;
    int has_night;
} sent_cmd_t;

#define MAX_SENT 4096
static pthread_mutex_t g_sent_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_sent_cond = PTHREAD_COND_INITIALIZER;
static sent_cmd_t g_sent[MAX_SENT];
static int g_sent_count;
static int g_hold_worker;
static int g_worker_entered;
static int g_fence_done;
static mock_dict_t g_fence_cmd = { .type = "fence" };
static mock_dict_t g_hold_cmd = { .type = "hold" };

static void reset_recs(void)
{
    pthread_mutex_lock(&g_rec_lock);
    g_written_i64 = -1;
    g_i64_bool_calls = 0;
    g_fail_str = 0;
    g_fail_str_key = NULL;
    memset(&g_rec_night, 0, sizeof(g_rec_night));
    memset(&g_rec_corner, 0, sizeof(g_rec_corner));
    memset(&g_rec_limited, 0, sizeof(g_rec_limited));
    g_rec_night_hist_n = 0;
    pthread_mutex_unlock(&g_rec_lock);
}

static void set_info_night(int v)
{
    pthread_mutex_lock(&g_rec_lock);
    g_info_night = v;
    pthread_mutex_unlock(&g_rec_lock);
}
static void set_fail_str(int v)
{
    pthread_mutex_lock(&g_rec_lock);
    g_fail_str = v;
    pthread_mutex_unlock(&g_rec_lock);
}
static void set_fail_str_key(const char *k)
{
    pthread_mutex_lock(&g_rec_lock);
    g_fail_str_key = k;
    pthread_mutex_unlock(&g_rec_lock);
}
static void set_flips_left(int n)
{
    pthread_mutex_lock(&g_rec_lock);
    g_sync_flips_left = n;
    pthread_mutex_unlock(&g_rec_lock);
}
static int get_flips_left(void)
{
    int n;
    pthread_mutex_lock(&g_rec_lock);
    n = g_sync_flips_left;
    pthread_mutex_unlock(&g_rec_lock);
    return n;
}
static void set_supersede_hook(uint32_t gen, int extra)
{
    pthread_mutex_lock(&g_rec_lock);
    g_sync_supersede_gen = gen;
    g_sync_supersede_extra = extra;
    pthread_mutex_unlock(&g_rec_lock);
}
static void set_real_rc(int rc)
{
    pthread_mutex_lock(&g_rec_lock);
    g_real_rc = rc;
    pthread_mutex_unlock(&g_rec_lock);
}
static int get_real_calls(void)
{
    int n;
    pthread_mutex_lock(&g_rec_lock);
    n = g_real_calls;
    pthread_mutex_unlock(&g_rec_lock);
    return n;
}
static int get_real_last_night(void)
{
    int v;
    pthread_mutex_lock(&g_rec_lock);
    v = g_real_last_night;
    pthread_mutex_unlock(&g_rec_lock);
    return v;
}
static int get_i64_bool_calls(void)
{
    int n;
    pthread_mutex_lock(&g_rec_lock);
    n = g_i64_bool_calls;
    pthread_mutex_unlock(&g_rec_lock);
    return n;
}
static int64_t get_written_i64(void)
{
    int64_t v;
    pthread_mutex_lock(&g_rec_lock);
    v = g_written_i64;
    pthread_mutex_unlock(&g_rec_lock);
    return v;
}
static rec_val_t get_rec(const rec_val_t *src)
{
    rec_val_t r;
    pthread_mutex_lock(&g_rec_lock);
    r = *src;
    pthread_mutex_unlock(&g_rec_lock);
    return r;
}
static int get_hist(rec_val_t out[16])
{
    int n;
    pthread_mutex_lock(&g_rec_lock);
    n = g_rec_night_hist_n;
    if (out && n > 0)
        memcpy(out, g_rec_night_hist, (size_t)n * sizeof(*out));
    pthread_mutex_unlock(&g_rec_lock);
    return n;
}
static int sent_count_get(void)
{
    int n;
    pthread_mutex_lock(&g_sent_lock);
    n = g_sent_count;
    pthread_mutex_unlock(&g_sent_lock);
    return n;
}
static sent_cmd_t sent_at(int idx)
{
    sent_cmd_t c;
    pthread_mutex_lock(&g_sent_lock);
    assert(idx >= 0 && idx < g_sent_count);
    c = g_sent[idx];
    pthread_mutex_unlock(&g_sent_lock);
    return c;
}
static void *dio_session_get(void)
{
    void *s;
    pthread_mutex_lock(&advert_lock);
    s = g_alt_night_dio_session;
    pthread_mutex_unlock(&advert_lock);
    return s;
}
static void set_advert_state(void *session, void *displays, void *features, void *urls,
                             int ready, int published)
{
    pthread_mutex_lock(&advert_lock);
    advert_clear_locked();
    g_advert_session = session;
    g_advert_displays = displays ? cf_ret(displays) : NULL;
    g_advert_features = features ? cf_ret(features) : NULL;
    g_advert_suggest_urls = urls ? cf_ret(urls) : NULL;
    g_advert_ready = ready;
    g_advert_published = published;
    g_advert_map_view = alt_map_view_get();
    g_advert_scale = alt_scale_get();
    pthread_mutex_unlock(&advert_lock);
}

static void *t_str(void *a, const char *s, unsigned enc)
{
    int deny;
    (void)a; (void)enc;
    pthread_mutex_lock(&g_rec_lock);
    deny = g_fail_str || (g_fail_str_key && s && !strcmp(s, g_fail_str_key));
    pthread_mutex_unlock(&g_rec_lock);
    return deny ? NULL : (void *)(uintptr_t)s;
}
static void *t_ret(void *p)
{
    if (is_mock_dict(p)) {
        mock_dict_t *md = (mock_dict_t *)p;
        int prev = __atomic_fetch_add(&md->refcnt, 1, __ATOMIC_RELAXED);
        assert(prev > 0);
    } else if (is_mock_arr(p)) {
        mock_arr_t *arr = (mock_arr_t *)p;
        int prev = __atomic_fetch_add(&arr->refcnt, 1, __ATOMIC_RELAXED);
        assert(prev > 0);
    }
    return p;
}
static void t_rel(void *p)
{
    if (is_mock_dict(p)) {
        mock_dict_t *md = (mock_dict_t *)p;
        int prev = __atomic_fetch_sub(&md->refcnt, 1, __ATOMIC_ACQ_REL);
        assert(prev > 0);
        if (prev == 1) {
            int i;
            for (i = 0; i < md->child_count; ++i) {
                if (md->child_vals[i]) {
                    t_rel(md->child_vals[i]);
                    md->child_vals[i] = NULL;
                }
            }
            md->child_count = 0;
            md->params = NULL;
            __atomic_fetch_sub(&g_live_dicts, 1, __ATOMIC_RELEASE);
        }
    } else if (is_mock_arr(p)) {
        mock_arr_t *arr = (mock_arr_t *)p;
        int prev = __atomic_fetch_sub(&arr->refcnt, 1, __ATOMIC_ACQ_REL);
        assert(prev > 0);
        if (prev == 1) {
            int i;
            for (i = 0; i < arr->count; ++i)
                t_rel((void *)(uintptr_t)arr->items[i]);
        }
    }
}
static void *t_dictm(void *a, int cap, const void *kcb, const void *vcb)
{
    unsigned idx;
    (void)a; (void)cap; (void)kcb; (void)vcb;
    idx = __atomic_fetch_add(&g_dict_next, 1, __ATOMIC_RELAXED);
    assert(idx < MAX_DICTS);
    memset(&g_dicts[idx], 0, sizeof(g_dicts[idx]));
    __atomic_store_n(&g_dicts[idx].refcnt, 1, __ATOMIC_RELEASE);
    __atomic_fetch_add(&g_live_dicts, 1, __ATOMIC_RELEASE);
    return &g_dicts[idx];
}
static void *t_arrm(void *a, int cap, const void *cb)
{
    unsigned idx;
    (void)a; (void)cap; (void)cb;
    idx = __atomic_fetch_add(&g_arr_next, 1, __ATOMIC_RELAXED);
    assert(idx < MAX_ARRS);
    memset(&g_arrs[idx], 0, sizeof(g_arrs[idx]));
    __atomic_store_n(&g_arrs[idx].refcnt, 1, __ATOMIC_RELEASE);
    return &g_arrs[idx];
}
static int t_arrcount(void *a) { return ((const mock_arr_t *)a)->count; }
static void *t_arridx(void *a, int i)
{
    const mock_arr_t *arr = (const mock_arr_t *)a;
    assert(i >= 0 && i < arr->count);
    return (void *)(uintptr_t)arr->items[i];
}
static int t_arrappc(void *a, const char *s, size_t len)
{
    mock_arr_t *arr = (mock_arr_t *)a;
    int fail;
    assert(len == SIZE_MAX);
    pthread_mutex_lock(&g_rec_lock);
    fail = (g_arrappc_calls++ == g_fail_arrappc_at);
    pthread_mutex_unlock(&g_rec_lock);
    if (fail) return -1;
    assert(arr->count < 8);
    arr->items[arr->count++] = s;
    return 0;
}
static void t_arrapp(void *a, const void *v)
{
    mock_arr_t *arr = (mock_arr_t *)a;
    assert(__atomic_load_n(&arr->refcnt, __ATOMIC_ACQUIRE) > 0);
    assert(arr->count < 8);
    arr->items[arr->count++] = t_ret((void *)(uintptr_t)v);
}
static int t_arrappi64(void *a, int64_t v)
{
    t_arrapp(a, (const void *)(intptr_t)v);
    return 0;
}
static void *t_getval(void *d, const void *k)
{
    (void)d;
    if (k && !strcmp((const char *)k, "uuid")) return (void *)(uintptr_t)"main-uuid";
    return NULL;
}
static void *t_copydisp(void *arg, int32_t *err)
{
    mock_dict_t *d = (mock_dict_t *)t_dictm(NULL, 0, NULL, NULL);
    (void)arg;
    d->uuid = "main-uuid";
    if (err) *err = 0;
    return d;
}
static void t_set(void *d, const void *k, const void *v)
{
    const char *ks = (const char *)k;
    int do_flip = 0;
    uint32_t sup_gen = 0;
    int sup_extra = 0;
    if (!ks) return;
    if (is_mock_dict(d)) {
        mock_dict_t *md = (mock_dict_t *)d;
        assert(__atomic_load_n(&md->refcnt, __ATOMIC_ACQUIRE) > 0);
        if (is_mock_dict(v) || is_mock_arr(v)) {
            int i, found = 0;
            for (i = 0; i < md->child_count; ++i) {
                if (!strcmp(md->child_keys[i], ks)) {
                    void *old = md->child_vals[i];
                    md->child_vals[i] = t_ret((void *)(uintptr_t)v);
                    if (old) t_rel(old);
                    found = 1;
                    break;
                }
            }
            if (!found) {
                assert(md->child_count < MAX_CHILDREN);
                md->child_keys[md->child_count] = ks;
                md->child_vals[md->child_count] = t_ret((void *)(uintptr_t)v);
                md->child_count++;
            }
        }
        if (!strcmp(ks, "type")) md->type = (const char *)v;
        else if (!strcmp(ks, "uuid")) md->uuid = (const char *)v;
        else if (!strcmp(ks, "params") && is_mock_dict(v)) md->params = (mock_dict_t *)(uintptr_t)v;
        else if (!strcmp(ks, "nightMode")) {
            md->night_val = v;
            md->has_night = 1;
        }
    }
    pthread_mutex_lock(&g_rec_lock);
    if (!strcmp(ks, "properties")) {
        g_cluster_props = (const mock_arr_t *)v;
    } else if (!strcmp(ks, "nightMode")) {
        g_rec_night.dict = d;
        g_rec_night.val = v;
        g_rec_night.count++;
        if (g_rec_night_hist_n < (int)(sizeof(g_rec_night_hist) / sizeof(g_rec_night_hist[0]))) {
            g_rec_night_hist[g_rec_night_hist_n].dict = d;
            g_rec_night_hist[g_rec_night_hist_n].val = v;
            g_rec_night_hist[g_rec_night_hist_n].count = 1;
            g_rec_night_hist_n++;
        }
        if (g_sync_supersede_gen != 0) {
            sup_gen = g_sync_supersede_gen;
            sup_extra = g_sync_supersede_extra;
            g_sync_supersede_gen = 0;
            g_sync_supersede_extra = 0;
        } else if (g_sync_flips_left > 0) {
            g_sync_flips_left--;
            do_flip = 1;
        }
    } else if (!strcmp(ks, "cornerMasks")) {
        g_rec_corner.dict = d;
        g_rec_corner.val = v;
        g_rec_corner.count++;
    } else if (!strcmp(ks, "limitedUI")) {
        g_rec_limited.dict = d;
        g_rec_limited.val = v;
        g_rec_limited.count++;
    }
    pthread_mutex_unlock(&g_rec_lock);
    if (sup_gen != 0) {
        uint64_t next_seq;
        pthread_mutex_lock(&advert_lock);
        g_alt_night_mode = 1;
        next_seq = ++g_alt_night_seq;
        pthread_mutex_unlock(&advert_lock);
        assert(alt_send_cluster_night_mode_seq(sup_gen, 1, "racer-t2", next_seq) == 0);
        if (sup_extra) {
            pthread_mutex_lock(&advert_lock);
            g_alt_night_mode = 0;
            ++g_alt_night_seq;
            pthread_mutex_unlock(&advert_lock);
        }
    } else if (do_flip) {
        pthread_mutex_lock(&advert_lock);
        g_alt_night_mode = !g_alt_night_mode;
        ++g_alt_night_seq;
        pthread_mutex_unlock(&advert_lock);
    }
}
static int t_seti(void *d, const void *k, int64_t v)
{
    const char *ks = (const char *)k;
    if (!ks) return 0;
    if (is_mock_dict(d)) {
        mock_dict_t *md = (mock_dict_t *)d;
        int i, found = 0;
        assert(__atomic_load_n(&md->refcnt, __ATOMIC_ACQUIRE) > 0);
        for (i = 0; i < md->i64_count; ++i) {
            if (!strcmp(md->i64_keys[i], ks)) {
                md->i64_vals[i] = v;
                found = 1;
                break;
            }
        }
        if (!found) {
            assert(md->i64_count < MAX_I64);
            md->i64_keys[md->i64_count] = ks;
            md->i64_vals[md->i64_count] = v;
            md->i64_count++;
        }
    }
    pthread_mutex_lock(&g_rec_lock);
    if (!strcmp(ks, "nightMode") || !strcmp(ks, "cornerMasks") || !strcmp(ks, "limitedUI"))
        g_i64_bool_calls++;
    if (!strcmp(ks, "nightMode"))
        g_written_i64 = v;
    pthread_mutex_unlock(&g_rec_lock);
    return 0;
}
static int64_t mock_get_i64(const void *d, const char *k)
{
    const mock_dict_t *md = (const mock_dict_t *)d;
    int i;
    assert(is_mock_dict(d));
    for (i = 0; i < md->i64_count; ++i) {
        if (!strcmp(md->i64_keys[i], k)) return md->i64_vals[i];
    }
    assert(!"missing expected int64 key in mock_dict");
    return 0;
}
static void *mock_get_child(const void *d, const char *k)
{
    const mock_dict_t *md = (const mock_dict_t *)d;
    int i;
    assert(is_mock_dict(d));
    for (i = 0; i < md->child_count; ++i) {
        if (!strcmp(md->child_keys[i], k)) return md->child_vals[i];
    }
    return NULL;
}
static void check_rect(const void *d, int64_t x, int64_t y, int64_t w, int64_t h)
{
    assert(mock_get_i64(d, "originXPixels") == x);
    assert(mock_get_i64(d, "originYPixels") == y);
    assert(mock_get_i64(d, "widthPixels") == w);
    assert(mock_get_i64(d, "heightPixels") == h);
}
/* Strictly POSIX trylock from a peer thread (avoids self-trylock on DEFAULT mutex). */
static void *trylock_advert_probe(void *arg)
{
    int *saw_busy = (int *)arg;
    int rc = pthread_mutex_trylock(&advert_lock);
    *saw_busy = (rc == EBUSY);
    if (rc == 0) pthread_mutex_unlock(&advert_lock);
    return NULL;
}
static int64_t t_geti(void *d, const void *k, int32_t *err)
{
    int is_night = (k && !strcmp((const char *)k, "nightMode"));
    int probe, val;
    (void)d;
    if (err) *err = is_night ? 0 : -1;
    pthread_mutex_lock(&g_rec_lock);
    probe = is_night && g_check_advert_lock_on_geti64;
    val = g_info_night;
    pthread_mutex_unlock(&g_rec_lock);
    if (probe) {
        pthread_t th;
        int busy = 0;
        assert(pthread_create(&th, NULL, trylock_advert_probe, &busy) == 0);
        assert(pthread_join(th, NULL) == 0);
        pthread_mutex_lock(&g_rec_lock);
        g_geti64_saw_advert_locked = busy;
        pthread_mutex_unlock(&g_rec_lock);
    }
    return val;
}
static int64_t t_geti_val(void *v, int32_t *err)
{
    (void)v;
    if (err) *err = 0;
    return 0;
}
static int t_sendcmd(void *session, void *cmd, void *completion, void *ctx)
{
    const mock_dict_t *c = (cmd == &g_fence_cmd || cmd == &g_hold_cmd || is_mock_dict(cmd))
                               ? (const mock_dict_t *)cmd : NULL;
    pthread_mutex_lock(&g_sent_lock);
    if (c && c->type && !strcmp(c->type, "hold")) {
        g_worker_entered = 1;
        pthread_cond_broadcast(&g_sent_cond);
        while (g_hold_worker)
            pthread_cond_wait(&g_sent_cond, &g_sent_lock);
        g_worker_entered = 0;
    } else if (c && c->type && !strcmp(c->type, "fence")) {
        g_fence_done++;
        pthread_cond_broadcast(&g_sent_cond);
    } else if (c && c->type) {
        assert(g_sent_count < MAX_SENT);
        g_sent[g_sent_count].session = session;
        g_sent[g_sent_count].type = c->type;
        g_sent[g_sent_count].uuid = c->params ? c->params->uuid : NULL;
        g_sent[g_sent_count].night_val = c->params ? c->params->night_val : NULL;
        g_sent[g_sent_count].has_night = c->params ? c->params->has_night : 0;
        g_sent_count++;
        pthread_cond_broadcast(&g_sent_cond);
    }
    pthread_mutex_unlock(&g_sent_lock);
    if (completion)
        ((void (*)(int, void *, void *))completion)(0, NULL, ctx);
    return 0;
}
static int fake_real_set_night(void *session, uint8_t night, void *completion, void *ctx)
{
    int rc;
    (void)session; (void)completion; (void)ctx;
    pthread_mutex_lock(&g_rec_lock);
    g_real_calls++;
    g_real_last_night = night;
    rc = g_real_rc;
    pthread_mutex_unlock(&g_rec_lock);
    return rc;
}

static void *test_dlsym(void *handle, const char *symbol)
{
    if (!strcmp(symbol, "AirPlayReceiverSessionSetNightMode")) {
        assert(handle == RTLD_NEXT);
        return (void *)(uintptr_t)fake_real_set_night;
    }
    assert(handle == RTLD_DEFAULT);
    if (!strcmp(symbol, "CFStringCreateWithCString")) return (void *)(uintptr_t)t_str;
    if (!strcmp(symbol, "CFArrayCreateMutable")) return (void *)(uintptr_t)t_arrm;
    if (!strcmp(symbol, "CFArrayAppendCString")) return (void *)(uintptr_t)t_arrappc;
    if (!strcmp(symbol, "CFArrayAppendValue")) return (void *)(uintptr_t)t_arrapp;
    if (!strcmp(symbol, "CFArrayAppendInt64")) return (void *)(uintptr_t)t_arrappi64;
    if (!strcmp(symbol, "CFRetain")) return (void *)(uintptr_t)t_ret;
    if (!strcmp(symbol, "CFRelease")) return (void *)(uintptr_t)t_rel;
    if (!strcmp(symbol, "CFDictionarySetValue")) return (void *)(uintptr_t)t_set;
    if (!strcmp(symbol, "CFDictionaryCreateMutable")) return (void *)(uintptr_t)t_dictm;
    if (!strcmp(symbol, "CFDictionarySetInt64")) return (void *)(uintptr_t)t_seti;
    if (!strcmp(symbol, "CFDictionaryGetInt64")) return (void *)(uintptr_t)t_geti;
    if (!strcmp(symbol, "CFGetInt64")) return (void *)(uintptr_t)t_geti_val;
    if (!strcmp(symbol, "AirPlayReceiverSessionScreen_CopyDisplaysInfo")) return (void *)(uintptr_t)t_copydisp;
    if (!strcmp(symbol, "kCFTypeArrayCallBacks")) return &cb_arr_tag;
    if (!strcmp(symbol, "kCFLDictionaryKeyCallBacksCFLTypes")) return &cb_dk_tag;
    if (!strcmp(symbol, "kCFLDictionaryValueCallBacksCFLTypes")) return &cb_dv_tag;
    if (g_bool_sym_mode == BOOL_SYM_CFL) {
        if (!strcmp(symbol, "kCFLBooleanTrue")) return &g_cfl_true_slot;
        if (!strcmp(symbol, "kCFLBooleanFalse")) return &g_cfl_false_slot;
    } else if (g_bool_sym_mode == BOOL_SYM_CF) {
        if (!strcmp(symbol, "kCFBooleanTrue")) return &g_cf_true_slot;
        if (!strcmp(symbol, "kCFBooleanFalse")) return &g_cf_false_slot;
    } else if (g_bool_sym_mode == BOOL_SYM_MIXED) {
        if (!strcmp(symbol, "kCFLBooleanTrue")) return &g_cfl_true_slot;
        if (!strcmp(symbol, "kCFBooleanFalse")) return &g_cf_false_slot;
    } else if (g_bool_sym_mode == BOOL_SYM_NULL_DEREF) {
        if (!strcmp(symbol, "kCFLBooleanTrue")) return &g_null_slot;
        if (!strcmp(symbol, "kCFLBooleanFalse")) return &g_cfl_false_slot;
    } else if (g_bool_sym_mode == BOOL_SYM_BOTH) {
        if (!strcmp(symbol, "kCFLBooleanTrue")) return &g_cfl_true_slot;
        if (!strcmp(symbol, "kCFLBooleanFalse")) return &g_cfl_false_slot;
        if (!strcmp(symbol, "kCFBooleanTrue")) return &g_cf_true_slot;
        if (!strcmp(symbol, "kCFBooleanFalse")) return &g_cf_false_slot;
    } else if (g_bool_sym_mode == BOOL_SYM_NULL_DEREF_WITH_CF) {
        if (!strcmp(symbol, "kCFLBooleanTrue")) return &g_null_slot;
        if (!strcmp(symbol, "kCFLBooleanFalse")) return &g_cfl_false_slot;
        if (!strcmp(symbol, "kCFBooleanTrue")) return &g_cf_true_slot;
        if (!strcmp(symbol, "kCFBooleanFalse")) return &g_cf_false_slot;
    }
    return NULL;
}

/* Priority-2 fence: cannot execute in t_sendcmd until every earlier priority-2
 * command (including one already popped and before t_sendcmd) has finished. */
static void fence_worker(uint32_t gen)
{
    int target;
    pthread_mutex_lock(&g_sent_lock);
    target = g_fence_done + 1;
    pthread_mutex_unlock(&g_sent_lock);
    assert(alt_send_async_for_gen_key(gen, &g_fence_cmd, NULL, NULL, ALT_COMMAND_GENERIC) == 0);
    pthread_mutex_lock(&g_sent_lock);
    while (g_fence_done < target)
        pthread_cond_wait(&g_sent_cond, &g_sent_lock);
    pthread_mutex_unlock(&g_sent_lock);
}

static void hold_worker(uint32_t gen)
{
    pthread_mutex_lock(&g_sent_lock);
    g_hold_worker = 1;
    g_worker_entered = 0;
    pthread_mutex_unlock(&g_sent_lock);
    assert(alt_send_async_for_gen_key(gen, &g_hold_cmd, NULL, NULL, ALT_COMMAND_GENERIC) == 0);
    pthread_mutex_lock(&g_sent_lock);
    while (!g_worker_entered)
        pthread_cond_wait(&g_sent_cond, &g_sent_lock);
    pthread_mutex_unlock(&g_sent_lock);
}

static void release_worker(void)
{
    pthread_mutex_lock(&g_sent_lock);
    g_hold_worker = 0;
    pthread_cond_broadcast(&g_sent_cond);
    pthread_mutex_unlock(&g_sent_lock);
}

static void install_slot(void *session, uint32_t gen)
{
    pthread_mutex_lock(&alt_lock);
    memset(&alt_slots[0], 0, sizeof(alt_slots[0]));
    if (session && gen) {
        alt_slots[0].inUse = alt_slots[0].threadCreated = 1;
        alt_slots[0].session = session;
        alt_slots[0].avGeneration = gen;
    }
    g_alt_session = session;
    g_alt_session_gen = gen;
    pthread_mutex_unlock(&alt_lock);
}

static void test_cf_init_booleans(void)
{
    g_bool_sym_mode = BOOL_SYM_NONE;
    cf_ok = -1;
    assert(cf_init() == 1 && disp_ok == 1);
    assert(cf_bool_true == NULL && cf_bool_false == NULL);

    /* Never mix kCFLBooleanTrue with kCFBooleanFalse */
    g_bool_sym_mode = BOOL_SYM_MIXED;
    cf_ok = -1;
    assert(cf_init() == 1 && disp_ok == 1);
    assert(cf_bool_true == NULL && cf_bool_false == NULL);

    /* Non-NULL exported slot holding NULL pointer -> treated as unavailable */
    g_bool_sym_mode = BOOL_SYM_NULL_DEREF;
    cf_ok = -1;
    assert(cf_init() == 1 && disp_ok == 1);
    assert(cf_bool_true == NULL && cf_bool_false == NULL);

    g_bool_sym_mode = BOOL_SYM_CF;
    cf_ok = -1;
    assert(cf_init() == 1 && disp_ok == 1);
    assert(cf_bool_true == CF_MOCK_TRUE && cf_bool_false == CF_MOCK_FALSE);

    /* kCFL null-deref falls back cleanly to valid matched kCF pair */
    g_bool_sym_mode = BOOL_SYM_NULL_DEREF_WITH_CF;
    cf_ok = -1;
    assert(cf_init() == 1 && disp_ok == 1);
    assert(cf_bool_true == CF_MOCK_TRUE && cf_bool_false == CF_MOCK_FALSE);

    /* When both exist, kCFL pair takes precedence over kCF pair */
    g_bool_sym_mode = BOOL_SYM_BOTH;
    cf_ok = -1;
    assert(cf_init() == 1 && disp_ok == 1);
    assert(cf_bool_true == MOCK_TRUE && cf_bool_false == MOCK_FALSE);

    g_bool_sym_mode = BOOL_SYM_CFL;
    cf_ok = -1;
    assert(cf_init() == 1 && disp_ok == 1);
    assert(cf_bool_true == MOCK_TRUE && cf_bool_false == MOCK_FALSE);
}

static void test_cluster_dict_and_modernize(void)
{
    mock_dict_t *main_d;
    void *d;
    int live;
    rec_val_t rc_n, rc_c, rc_l;

    reset_recs();
    g_cluster_props = NULL;
    g_arrappc_calls = 0;
    g_fail_arrappc_at = -1;
    cf_arrappc = t_arrappc;
    d = build_cluster_dict(0, 0);
    assert(d != NULL);
    assert(g_cluster_props != NULL && g_cluster_props->count == 2);
    assert(!strcmp((const char *)g_cluster_props->items[0], "Instrument Cluster"));
    assert(!strcmp((const char *)g_cluster_props->items[1], "showsInstruments"));
    t_rel(d);
    rc_c = get_rec(&g_rec_corner); rc_n = get_rec(&g_rec_night); rc_l = get_rec(&g_rec_limited);
    assert(get_i64_bool_calls() == 0);
    assert(rc_c.count == 1 && rc_c.val == MOCK_FALSE);
    assert(rc_n.count == 1 && rc_n.val == MOCK_FALSE);
    assert(rc_l.count == 1 && rc_l.val == MOCK_FALSE);

    reset_recs();
    g_cluster_props = NULL;
    cf_arrappc = NULL;
    d = build_cluster_dict(1, 1);
    assert(d != NULL);
    assert(g_cluster_props != NULL && g_cluster_props->count == 2);
    assert(!strcmp((const char *)g_cluster_props->items[0], "Instrument Cluster"));
    assert(!strcmp((const char *)g_cluster_props->items[1], "showsInstruments"));
    t_rel(d);
    rc_c = get_rec(&g_rec_corner); rc_n = get_rec(&g_rec_night); rc_l = get_rec(&g_rec_limited);
    assert(get_i64_bool_calls() == 0);
    assert(rc_c.count == 1 && rc_c.val == MOCK_FALSE);
    assert(rc_n.count == 1 && rc_n.val == MOCK_TRUE);
    assert(rc_l.count == 1 && rc_l.val == MOCK_FALSE);
    cf_arrappc = t_arrappc;

    main_d = (mock_dict_t *)t_dictm(NULL, 0, NULL, NULL);
    reset_recs();
    assert(main_disp_modernize(main_d, 0) == 0);
    rc_c = get_rec(&g_rec_corner); rc_n = get_rec(&g_rec_night); rc_l = get_rec(&g_rec_limited);
    assert(get_i64_bool_calls() == 0);
    assert(rc_c.dict == main_d && rc_c.val == MOCK_FALSE);
    assert(rc_n.dict == main_d && rc_n.val == MOCK_FALSE);
    assert(rc_l.dict == main_d && rc_l.val == MOCK_FALSE);

    reset_recs();
    assert(main_disp_modernize(main_d, 1) == 0);
    rc_c = get_rec(&g_rec_corner); rc_n = get_rec(&g_rec_night); rc_l = get_rec(&g_rec_limited);
    assert(get_i64_bool_calls() == 0);
    assert(rc_c.dict == main_d && rc_c.val == MOCK_FALSE);
    assert(rc_n.dict == main_d && rc_n.val == MOCK_TRUE);
    assert(rc_l.dict == main_d && rc_l.val == MOCK_FALSE);

    /* set_bool failure rejects both cluster dict and main_disp_modernize without leaks */
    {
        static const char *const keys[] = { "cornerMasks", "nightMode", "limitedUI" };
        unsigned i;
        for (i = 0; i < 3; ++i) {
            live = live_dicts_get();
            reset_recs();
            set_fail_str_key(keys[i]);
            assert(build_cluster_dict(1, 0) == NULL);
            assert(main_disp_modernize(main_d, 1) == -1);
            set_fail_str_key(NULL);
            assert(live_dicts_get() == live);
        }
    }
    t_rel(main_d);

    live = live_dicts_get();
    g_cluster_props = NULL;
    g_arrappc_calls = 0;
    g_fail_arrappc_at = 1;
    assert(build_cluster_dict(0, 0) == NULL);
    assert(g_cluster_props == NULL && live_dicts_get() == live);
    g_fail_arrappc_at = -1;

    /* #148: Synchronized mode omits "showsInstruments" (both CF array append paths),
     * while Complementary advertises it; payloads shorter than 5 bytes are ignored. */
    {
        uint8_t cfg_sync[5] = { 1, 0, 2, 1, 0 };
        uint8_t cfg_sync_nz[5] = { 1, 0, 2, 2, 0 };
        uint8_t cfg_comp[5] = { 1, 0, 2, 0, 0 };
        uint8_t cfg_short4[4] = { 1, 0, 2, 0 };
        uint8_t cfg_short3[3] = { 1, 0, 2 };
        uint8_t cfg_short2[2] = { 0, 1 };

        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_sync, sizeof(cfg_sync), NULL);
        assert(alt_map_view_get() == ALT_MAP_VIEW_SYNCHRONIZED);

        /* Truncated <5-byte CMD_ALT_CFG must be ignored without clobbering state. */
        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_short2, sizeof(cfg_short2), NULL);
        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_short3, sizeof(cfg_short3), NULL);
        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_short4, sizeof(cfg_short4), NULL);
        assert(alt_map_view_get() == ALT_MAP_VIEW_SYNCHRONIZED);

        live = live_dicts_get();
        reset_recs();
        g_cluster_props = NULL;
        cf_arrappc = t_arrappc;
        d = build_cluster_dict(0, 0);
        assert(d != NULL);
        assert(g_cluster_props != NULL && g_cluster_props->count == 1);
        assert(!strcmp((const char *)g_cluster_props->items[0], "Instrument Cluster"));
        t_rel(d);
        assert(live_dicts_get() == live);

        reset_recs();
        g_cluster_props = NULL;
        cf_arrappc = NULL;
        d = build_cluster_dict(1, 1);
        assert(d != NULL);
        assert(g_cluster_props != NULL && g_cluster_props->count == 1);
        assert(!strcmp((const char *)g_cluster_props->items[0], "Instrument Cluster"));
        t_rel(d);
        assert(live_dicts_get() == live);
        cf_arrappc = t_arrappc;

        /* Any non-zero 4th byte maps to Synchronized. */
        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_sync_nz, sizeof(cfg_sync_nz), NULL);
        assert(alt_map_view_get() == ALT_MAP_VIEW_SYNCHRONIZED);

        /* Explicit 5-byte Complementary restores showsInstruments. */
        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_comp, sizeof(cfg_comp), NULL);
        assert(alt_map_view_get() == ALT_MAP_VIEW_COMPLEMENTARY);
        reset_recs();
        g_cluster_props = NULL;
        d = build_cluster_dict(0, 0);
        assert(d != NULL);
        assert(g_cluster_props != NULL && g_cluster_props->count == 2);
        assert(!strcmp((const char *)g_cluster_props->items[0], "Instrument Cluster"));
        assert(!strcmp((const char *)g_cluster_props->items[1], "showsInstruments"));
        t_rel(d);
        assert(live_dicts_get() == live);
    }

    /* #190: Cluster render scale (5th byte of CMD_ALT_CFG: 0=1440x542, 1=1792x672,
     * 2=1920x720; out-of-range clamps to 0=1440x542; <5-byte frames ignored). */
    {
        uint8_t cfg_balanced[5] = { 1, 0, 2, 0, ALT_SCALE_BALANCED };
        uint8_t cfg_compact[5]  = { 1, 0, 2, 0, ALT_SCALE_COMPACT };
        uint8_t cfg_bad[5]      = { 1, 0, 2, 0, 9 };
        uint8_t cfg_ff[5]       = { 1, 0, 2, 0, 0xff };
        uint8_t cfg_short4[4]   = { 0, 1, 0, 1 };
        const mock_arr_t *vas;

        assert(alt_scale_get() == ALT_SCALE_STANDARD);
        assert(alt_active_geom()->w == 1440 && alt_active_geom()->h == 542);
        live = live_dicts_get();
        d = build_cluster_dict(0, 0);
        assert(d != NULL);
        assert(mock_get_i64(d, "widthPixels") == 1440 && mock_get_i64(d, "heightPixels") == 542);
        assert(mock_get_i64(d, "widthPhysical") == 292 && mock_get_i64(d, "heightPhysical") == 110);
        vas = (const mock_arr_t *)mock_get_child(d, "viewAreas");
        assert(vas && is_mock_arr(vas) && vas->count == 3);
        check_rect(vas->items[0], 0, 0, 1440, 542);
        check_rect(mock_get_child(vas->items[0], "safeArea"), FULL_SAFE_X, FULL_SAFE_Y, FULL_SAFE_W, FULL_SAFE_H);
        check_rect(mock_get_child(vas->items[1], "safeArea"), SMALLSCREEN_SAFE_X, SMALLSCREEN_SAFE_Y, SMALLSCREEN_SAFE_W, SMALLSCREEN_SAFE_H);
        check_rect(mock_get_child(vas->items[2], "safeArea"), CLASSICSCREEN_SAFE_X, SMALLSCREEN_SAFE_Y, CLASSICSCREEN_SAFE_W, SMALLSCREEN_SAFE_H);
        t_rel(d);
        assert(live_dicts_get() == live);

        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_balanced, sizeof(cfg_balanced), NULL);
        assert(alt_scale_get() == ALT_SCALE_BALANCED);
        assert(alt_active_geom()->w == 1792 && alt_active_geom()->h == 672);
        live = live_dicts_get();
        d = build_cluster_dict(0, 0);
        assert(d != NULL);
        assert(mock_get_i64(d, "widthPixels") == 1792 && mock_get_i64(d, "heightPixels") == 672);
        assert(mock_get_i64(d, "widthPhysical") == 292 && mock_get_i64(d, "heightPhysical") == 110);
        vas = (const mock_arr_t *)mock_get_child(d, "viewAreas");
        assert(vas && is_mock_arr(vas) && vas->count == 3);
        check_rect(vas->items[0], 0, 0, 1792, 672);
        check_rect(mock_get_child(vas->items[0], "safeArea"), 412, 108, 972, 364);
        check_rect(mock_get_child(vas->items[1], "safeArea"), 134, 108, 432, 364);
        check_rect(mock_get_child(vas->items[2], "safeArea"), 670, 108, 448, 364);
        t_rel(d);
        assert(live_dicts_get() == live);

        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_compact, sizeof(cfg_compact), NULL);
        assert(alt_scale_get() == ALT_SCALE_COMPACT);
        assert(alt_active_geom()->w == 1920 && alt_active_geom()->h == 720);
        live = live_dicts_get();
        d = build_cluster_dict(0, 2);
        assert(d != NULL);
        assert(mock_get_i64(d, "widthPixels") == 1920 && mock_get_i64(d, "heightPixels") == 720);
        assert(mock_get_i64(d, "widthPhysical") == 292 && mock_get_i64(d, "heightPhysical") == 110);
        vas = (const mock_arr_t *)mock_get_child(d, "viewAreas");
        assert(vas && is_mock_arr(vas) && vas->count == 3);
        check_rect(vas->items[0], 0, 0, 1920, 720);
        check_rect(mock_get_child(vas->items[0], "safeArea"), 442, 116, 1040, 392);
        check_rect(mock_get_child(vas->items[1], "safeArea"), 144, 116, 464, 392);
        check_rect(mock_get_child(vas->items[2], "safeArea"), 716, 116, 480, 392);
        t_rel(d);
        assert(live_dicts_get() == live);

        /* NULL payload and truncated 4-byte packet must not clobber any field. */
        cfg_on_cmd(CMD_ALT_CFG, 0, NULL, 5, NULL);
        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_short4, sizeof(cfg_short4), NULL);
        assert(alt_user_enable_get() == 1 && alt_url_mode_get() == 0 &&
               alt_layout_get() == 2 && alt_map_view_get() == 0 &&
               alt_scale_get() == ALT_SCALE_COMPACT);

        /* Out-of-range 5th byte (0xff and 9) clamps back to Standard. */
        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_ff, sizeof(cfg_ff), NULL);
        assert(alt_scale_get() == ALT_SCALE_STANDARD);
        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_compact, sizeof(cfg_compact), NULL);
        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_bad, sizeof(cfg_bad), NULL);
        assert(alt_scale_get() == ALT_SCALE_STANDARD);
        assert(alt_active_geom()->w == 1440 && alt_active_geom()->h == 542);
    }

    /* #196: Speed Limit Sign (optional 6th byte of CMD_ALT_CFG: 0=no, 1=yes, 2=user).
     * A 5-byte payload (older Java) and any out-of-range value mean no, the only
     * value before #196.  The URL names the value in every zone and RGI state. */
    {
        uint8_t cfg_yes[6]  = { 1, 0, 2, 0, 0, ALT_SPEED_LIMIT_YES };
        uint8_t cfg_user[6] = { 1, 0, 2, 0, 0, ALT_SPEED_LIMIT_USER };
        uint8_t cfg_bad[6]  = { 1, 0, 2, 0, 0, 3 };
        uint8_t cfg_old[5]  = { 1, 0, 2, 0, 0 };
        uint8_t cfg_short4[4] = { 0, 1, 0, 1 };

        assert(alt_speed_limit_get() == ALT_SPEED_LIMIT_NO);
        assert(strstr(alt_cluster_url(), "&showSpeedLimit=no") != NULL);
        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_yes, sizeof(cfg_yes), NULL);
        assert(alt_speed_limit_get() == ALT_SPEED_LIMIT_YES);
        assert(alt_scale_get() == ALT_SCALE_STANDARD && alt_layout_get() == 2);
        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_short4, sizeof(cfg_short4), NULL);
        assert(alt_speed_limit_get() == ALT_SPEED_LIMIT_YES);
        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_old, sizeof(cfg_old), NULL);
        assert(alt_speed_limit_get() == ALT_SPEED_LIMIT_NO);
        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_user, sizeof(cfg_user), NULL);
        assert(alt_speed_limit_get() == ALT_SPEED_LIMIT_USER);
        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_bad, sizeof(cfg_bad), NULL);
        assert(alt_speed_limit_get() == ALT_SPEED_LIMIT_NO);
        assert(!strcmp(alt_cluster_url_for_mode(ALT_ZONE_FULLSCREEN),
                       "maps:/car/instrumentcluster?showETA=yes&maneuverLayout=rightAligned&showSpeedLimit=no"));
    }

    /* #218: experimental Traffic (optional 7th byte of CMD_ALT_CFG: 1 = append the
     * guessed showTraffic=yes).  Absent, 0 or any other value means Off. */
    {
        uint8_t cfg_on[7]    = { 1, 0, 2, 0, 0, ALT_SPEED_LIMIT_YES, ALT_TRAFFIC_ON };
        uint8_t cfg_odd[7]   = { 1, 0, 2, 0, 0, ALT_SPEED_LIMIT_YES, 2 };
        uint8_t cfg_six[6]   = { 1, 0, 2, 0, 0, ALT_SPEED_LIMIT_YES };

        assert(alt_traffic_get() == ALT_TRAFFIC_OFF);
        assert(strstr(alt_cluster_url(), "showTraffic") == NULL);
        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_on, sizeof(cfg_on), NULL);
        assert(alt_traffic_get() == ALT_TRAFFIC_ON && alt_speed_limit_get() == ALT_SPEED_LIMIT_YES);
        assert(!strcmp(alt_cluster_url_for_mode(ALT_ZONE_FULLSCREEN),
                       "maps:/car/instrumentcluster?showETA=yes&maneuverLayout=rightAligned&showSpeedLimit=yes&showTraffic=yes"));
        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_six, sizeof(cfg_six), NULL);
        assert(alt_traffic_get() == ALT_TRAFFIC_OFF && alt_speed_limit_get() == ALT_SPEED_LIMIT_YES);
        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_on, sizeof(cfg_on), NULL);
        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_odd, sizeof(cfg_odd), NULL);
        assert(alt_traffic_get() == ALT_TRAFFIC_OFF);
        alt_speed_limit_set(ALT_SPEED_LIMIT_NO);
    }
}

static void test_set_bool_fallbacks(void)
{
    void *d = t_dictm(NULL, 0, NULL, NULL);

    reset_recs();
    cf_bool_true = NULL;
    cf_bool_false = NULL;
    assert(set_bool(d, "nightMode", 2) == 0);
    assert(set_bool(d, "nightMode", -1) == 0);
    assert(set_bool(d, "nightMode", INT_MIN) == 0);
    assert(set_bool(d, "nightMode", 0x100) == 0);
    assert(get_rec(&g_rec_night).count == 0 && get_written_i64() == 1 && get_i64_bool_calls() == 4);

    /* Partial (true, NULL): BOTH val=1 (non-NULL half) and val=0 fall back */
    reset_recs();
    cf_bool_true = MOCK_TRUE;
    cf_bool_false = NULL;
    assert(set_bool(d, "nightMode", 1) == 0);
    assert(get_rec(&g_rec_night).count == 0 && get_written_i64() == 1 && get_i64_bool_calls() == 1);
    assert(set_bool(d, "nightMode", 0) == 0);
    assert(get_rec(&g_rec_night).count == 0 && get_written_i64() == 0 && get_i64_bool_calls() == 2);

    /* Symmetric partial (NULL, false): BOTH val=0 and val=1 fall back */
    reset_recs();
    cf_bool_true = NULL;
    cf_bool_false = MOCK_FALSE;
    assert(set_bool(d, "nightMode", 0) == 0);
    assert(get_rec(&g_rec_night).count == 0 && get_written_i64() == 0 && get_i64_bool_calls() == 1);
    assert(set_bool(d, "nightMode", 1) == 0);
    assert(get_rec(&g_rec_night).count == 0 && get_written_i64() == 1 && get_i64_bool_calls() == 2);

    cf_bool_false = NULL;
    cf_dictseti = NULL;
    assert(set_bool(d, "nightMode", 1) == -1);
    cf_dictseti = (cf_dictseti_t)t_seti;
    set_fail_str(1);
    assert(set_bool(d, "nightMode", 1) == -1);
    set_fail_str(0);

    reset_recs();
    cf_bool_true = MOCK_TRUE;
    cf_bool_false = MOCK_FALSE;
    assert(set_bool(d, "nightMode", -1) == 0);
    assert(set_bool(d, "nightMode", INT_MIN) == 0);
    assert(set_bool(d, "nightMode", 0x100) == 0);
    assert(get_rec(&g_rec_night).count == 3 && get_rec(&g_rec_night).val == MOCK_TRUE);
    assert(get_i64_bool_calls() == 0);
    set_fail_str(1);
    assert(set_bool(d, "nightMode", 1) == -1);
    assert(get_rec(&g_rec_night).count == 3 && get_i64_bool_calls() == 0);
    set_fail_str(0);
    cf_dictset = NULL;
    assert(set_bool(d, "nightMode", 1) == -1);
    cf_dictset = t_set;
    t_rel(d);
}

typedef struct {
    void *session;
    void *info;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int ready;
} race_ctx_t;

static void race_barrier(race_ctx_t *ctx)
{
    pthread_mutex_lock(&ctx->mu);
    if (++ctx->ready < 2) {
        while (ctx->ready < 2)
            pthread_cond_wait(&ctx->cv, &ctx->mu);
    } else {
        pthread_cond_broadcast(&ctx->cv);
    }
    pthread_mutex_unlock(&ctx->mu);
}

static void *race_dio_thread(void *arg)
{
    race_ctx_t *ctx = (race_ctx_t *)arg;
    int i;
    race_barrier(ctx);
    for (i = 0; i < 200; ++i)
        assert(AirPlayReceiverSessionSetNightMode(ctx->session, (uint8_t)(i & 1), NULL, NULL) == 0);
    return NULL;
}

static void *race_idr_info_thread(void *arg)
{
    race_ctx_t *ctx = (race_ctx_t *)arg;
    int i;
    race_barrier(ctx);
    for (i = 0; i < 200; ++i) {
        alt_on_server_info(ctx->session, ctx->info);
        (void)alt_night_sync(8, "first-IDR");
    }
    return NULL;
}

static void test_set_night_and_sync(void)
{
    mock_dict_t *info = (mock_dict_t *)t_dictm(NULL, 0, NULL, NULL);
    rec_val_t hist[16];
    sent_cmd_t c;
    uint64_t seq0, seq1;
    int base_sent, live, rc;

    sess_sendcmd = t_sendcmd;

    /* Pre-session SetNightMode: uint8_t Boolean ABI normalizes 0x02 -> 1, 0 -> 0 */
    pthread_mutex_lock(&advert_lock);
    g_alt_night_mode = 0;
    g_alt_night_dio_session = NULL;
    seq0 = g_alt_night_seq;
    pthread_mutex_unlock(&advert_lock);
    assert(AirPlayReceiverSessionSetNightMode(g_mock_session, (uint8_t)0x100, NULL, NULL) == 0);
    assert(get_real_calls() == 1 && get_real_last_night() == 0);
    assert(alt_night_mode_snapshot(&seq1) == 0 && seq1 == seq0 + 1);
    assert(AirPlayReceiverSessionSetNightMode(g_mock_session, 0x02, NULL, NULL) == 0);
    assert(get_real_calls() == 2 && get_real_last_night() == 1);
    assert(alt_night_mode_snapshot(&seq1) == 1 && seq1 == seq0 + 2);
    assert(dio_session_get() == g_mock_session);

    /* NULL session never mutates g_alt_night_* */
    assert(AirPlayReceiverSessionSetNightMode(NULL, 0, NULL, NULL) == 0);
    assert(alt_night_mode_snapshot(&seq0) == 1 && seq0 == seq1);
    assert(dio_session_get() == g_mock_session);

    install_slot(g_mock_session, 7);

    /* Stale session while gen=7 is live does not clobber ownership or mode */
    base_sent = sent_count_get();
    assert(AirPlayReceiverSessionSetNightMode(g_stale_session, 0, NULL, NULL) == 0);
    assert(alt_night_mode_snapshot(&seq0) == 1 && seq0 == seq1);
    assert(dio_session_get() == g_mock_session);

    /* first-IDR sends current nightMode as CFBoolean and worker dispatches it */
    live = live_dicts_get();
    assert(alt_night_sync(7, "first-IDR") == 0);
    fence_worker(7);
    assert(sent_count_get() == base_sent + 1);
    c = sent_at(base_sent);
    assert(c.session == g_mock_session && !strcmp(c.type, "setNightMode"));
    assert(!strcmp(c.uuid, CLUSTER_DISPLAY_UUID));
    assert(c.has_night && c.night_val == MOCK_TRUE);
    assert(live_dicts_get() == live);

    /* Repeating first-IDR with same seq still dispatches (unconditional sync) */
    base_sent = sent_count_get();
    assert(alt_night_sync(7, "first-IDR") == 0);
    fence_worker(7);
    assert(sent_count_get() == base_sent + 1 && sent_at(base_sent).night_val == MOCK_TRUE);

    /* Live SetNightMode(0) updates stock + worker dispatch to MOCK_FALSE */
    base_sent = sent_count_get();
    assert(AirPlayReceiverSessionSetNightMode(g_mock_session, 0, NULL, NULL) == 0);
    assert(get_real_last_night() == 0);
    fence_worker(7);
    assert(sent_count_get() == base_sent + 1 && sent_at(base_sent).night_val == MOCK_FALSE);
    assert(alt_night_mode_snapshot(&seq1) == 0);

    /* Stock failure on live session skips cluster sync AND does NOT poison cached state */
    base_sent = sent_count_get();
    set_real_rc(kNoMemoryErr);
    assert(AirPlayReceiverSessionSetNightMode(g_mock_session, 1, NULL, NULL) == kNoMemoryErr);
    set_real_rc(0);
    fence_worker(7);
    assert(sent_count_get() == base_sent);
    assert(alt_night_mode_snapshot(&seq0) == 0 && seq0 == seq1);

    /* TearDown-less switchover: s_old still owns active_gen=7, s_new owns g_advert_session */
    set_advert_state(g_stale_session, (void *)4, (void *)5, (void *)7, 1, 0);
    /* Late SetNightMode(s_old) must NOT commit or sync over s_new */
    base_sent = sent_count_get();
    assert(AirPlayReceiverSessionSetNightMode(g_mock_session, 1, NULL, NULL) == 0);
    fence_worker(7);
    assert(sent_count_get() == base_sent && alt_night_mode_snapshot(&seq0) == 0 && seq0 == seq1);
    /* Pre-session SetNightMode(s_new) MUST commit immediately for s_new */
    assert(AirPlayReceiverSessionSetNightMode(g_stale_session, 1, NULL, NULL) == 0);
    assert(alt_night_mode_snapshot(&seq0) == 1 && seq0 == seq1 + 1);
    assert(dio_session_get() == g_stale_session);
    /* Restore advert_session to NULL and mode to 0 for g_mock_session */
    advert_clear_for_session(NULL);
    assert(AirPlayReceiverSessionSetNightMode(g_mock_session, 0, NULL, NULL) == 0);
    fence_worker(7);
    assert(alt_night_mode_snapshot(&seq1) == 0);

    /* alt_night_sync(0, ...) resolves current live generation automatically */
    base_sent = sent_count_get();
    assert(alt_night_sync(0, "auto-gen") == 0);
    fence_worker(7);
    assert(sent_count_get() == base_sent + 1 && sent_at(base_sent).night_val == MOCK_FALSE);

    /* Stale seq after dispatch is dropped with balanced CF refs (no flash) */
    base_sent = sent_count_get();
    live = live_dicts_get();
    assert(alt_send_cluster_night_mode_seq(7, 1, "stale-post", seq1 - 1) == ALT_CMD_SUPERSEDED);
    assert(live_dicts_get() == live);
    fence_worker(7);
    assert(sent_count_get() == base_sent);

    /* Stale seq while worker is busy does NOT clobber queued newer command */
    hold_worker(7);
    base_sent = sent_count_get();
    assert(AirPlayReceiverSessionSetNightMode(g_mock_session, 1, NULL, NULL) == 0);
    assert(alt_night_mode_snapshot(&seq1) == 1);
    assert(alt_send_cluster_night_mode_seq(7, 0, "stale-queued", seq1 - 1) == ALT_CMD_SUPERSEDED);
    release_worker();
    fence_worker(7);
    assert(sent_count_get() == base_sent + 1 && sent_at(base_sent).night_val == MOCK_TRUE);

    /* alt_night_sync returns 0 on ALT_CMD_SUPERSEDED when after <= wm */
    pthread_mutex_lock(&advert_lock);
    g_alt_night_mode = 0;
    ++g_alt_night_seq;
    pthread_mutex_unlock(&advert_lock);
    reset_recs();
    set_supersede_hook(7, 0);
    assert(alt_night_sync(7, "first-IDR") == 0);
    fence_worker(7);
    assert(get_hist(hist) == 2); /* attempt 1 (0, superseded) + racer (1) */
    assert(sent_at(sent_count_get() - 1).night_val == MOCK_TRUE);

    /* alt_night_sync catches up on ALT_CMD_SUPERSEDED when after > wm */
    pthread_mutex_lock(&advert_lock);
    g_alt_night_mode = 0;
    ++g_alt_night_seq;
    pthread_mutex_unlock(&advert_lock);
    reset_recs();
    set_supersede_hook(7, 1);
    assert(alt_night_sync(7, "first-IDR") == 0);
    fence_worker(7);
    assert(get_hist(hist) == 3); /* attempt 1 (0) + racer (1) + catch-up (0) */
    assert(sent_at(sent_count_get() - 1).night_val == MOCK_FALSE);

    /* Single mid-construction flip -> retries once and dispatches final value */
    reset_recs();
    set_flips_left(1);
    pthread_mutex_lock(&advert_lock);
    g_alt_night_mode = 0;
    ++g_alt_night_seq;
    pthread_mutex_unlock(&advert_lock);
    assert(alt_night_sync(7, "first-IDR") == 0);
    fence_worker(7);
    assert(get_hist(hist) == 2 && hist[0].val == MOCK_FALSE && hist[1].val == MOCK_TRUE);
    assert(sent_at(sent_count_get() - 1).night_val == MOCK_TRUE);

    /* Repeated mid-construction flips -> bounded at 8 attempts, returns kWouldBlockErr */
    reset_recs();
    set_flips_left(12);
    pthread_mutex_lock(&advert_lock);
    g_alt_night_mode = 0;
    ++g_alt_night_seq;
    pthread_mutex_unlock(&advert_lock);
    rc = alt_night_sync(7, "first-IDR");
    assert(rc == kWouldBlockErr && get_hist(hist) == 8 && get_flips_left() == 4);
    set_flips_left(0);

    /* Construction error after set_bool flipped state stops immediately (no retry) */
    reset_recs();
    set_flips_left(2);
    set_fail_str_key("type");
    assert(alt_night_sync(7, "first-IDR") == kNoMemoryErr);
    set_fail_str_key(NULL);
    assert(get_rec(&g_rec_night).count == 1 && get_flips_left() == 1);
    set_flips_left(0);

    /* Generation rollover gen 7 -> 8 resets watermark; stale gen 7 cannot reset gen 8 */
    install_slot(g_mock_session, 8);
    assert(alt_night_mode_snapshot(&seq1) >= 0);
    assert(alt_send_cluster_night_mode_seq(8, 1, "gen8-init", 1) == 0);
    fence_worker(8);
    assert(sent_at(sent_count_get() - 1).night_val == MOCK_TRUE);
    assert(alt_send_cluster_night_mode_seq(8, 0, "gen8-hi", seq1 + 5) == 0);
    fence_worker(8);
    assert(alt_send_cluster_night_mode_seq(7, 1, "stale-gen7", 1) == kUnsupportedErr);
    assert(alt_send_cluster_night_mode_seq(8, 1, "gen8-stale", seq1 + 4) == ALT_CMD_SUPERSEDED);
    pthread_mutex_lock(&advert_lock);
    g_alt_night_seq = seq1 + 6;
    pthread_mutex_unlock(&advert_lock);

    /* Two-thread race starting with g_alt_night_dio_session == NULL (covers /info seeding) */
    fence_worker(8);
    pthread_mutex_lock(&advert_lock);
    g_alt_night_mode = 0;
    g_alt_night_dio_session = NULL;
    ++g_alt_night_seq;
    pthread_mutex_unlock(&advert_lock);
    set_info_night(1);
    set_advert_state(g_mock_session, (void *)4, (void *)5, (void *)7, 1, 1);
    {
        pthread_t t_dio, t_idr;
        race_ctx_t rctx;
        int final_night;
        rctx.session = g_mock_session;
        rctx.info = info;
        rctx.ready = 0;
        assert(pthread_mutex_init(&rctx.mu, NULL) == 0);
        assert(pthread_cond_init(&rctx.cv, NULL) == 0);
        assert(pthread_create(&t_dio, NULL, race_dio_thread, &rctx) == 0);
        assert(pthread_create(&t_idr, NULL, race_idr_info_thread, &rctx) == 0);
        assert(pthread_join(t_dio, NULL) == 0);
        assert(pthread_join(t_idr, NULL) == 0);
        assert(pthread_cond_destroy(&rctx.cv) == 0);
        assert(pthread_mutex_destroy(&rctx.mu) == 0);
        fence_worker(8);
        final_night = alt_night_mode_get();
        assert(sent_count_get() > 0);
        assert(sent_at(sent_count_get() - 1).night_val == (final_night ? MOCK_TRUE : MOCK_FALSE));
    }

    /* alt_command_revoke(8) + superseded generation reject without retrying */
    alt_command_revoke(8);
    assert(alt_night_sync(8, "first-IDR") == kUnsupportedErr);
    reset_recs();
    set_flips_left(2);
    install_slot(NULL, 0);
    assert(alt_night_sync(8, "first-IDR") == kUnsupportedErr);
    assert(get_rec(&g_rec_night).count == 1 && get_flips_left() == 1);
    set_flips_left(0);

    advert_clear_for_session(NULL);
    t_rel(info);
    alt_command_worker_shutdown();
}

int main(void)
{
    void *s = g_mock_session;
    mock_dict_t *info, *d0, *d1;
    mock_arr_t *displays;
    rec_val_t hist[16], rn;
    int saw_locked;

    alarm(10);
    setenv("ALTSCREEN_HANDLE_ALT", "1", 1);
    setenv("ALTSCREEN_ADVERT_DISPLAYS", "1", 1);
    unsetenv("CARPLAY_DIO_OWNER_MODE");
    __atomic_store_n(&g_alt_cfg_received, 1, __ATOMIC_RELEASE);
    alt_user_enable_set(1);

    test_cf_init_booleans();
    alt_syms_ok = 1;
    cf_arrcount = t_arrcount;
    cf_arridx = t_arridx;
    cf_getval = t_getval;

    /* Full advert_preflight -> CMD_ALT_CFG (scale/map_view) -> alt_on_server_info refresh */
    {
        uint8_t cfg_std[5] = { 1, 0, 2, ALT_MAP_VIEW_COMPLEMENTARY, ALT_SCALE_STANDARD };
        uint8_t cfg_sync_cmp[5] = { 1, 0, 2, ALT_MAP_VIEW_SYNCHRONIZED, ALT_SCALE_COMPACT };
        int s_ref_tag = 0;
        void *s_ref = &s_ref_tag;
        mock_dict_t *info_ref = (mock_dict_t *)t_dictm(NULL, 0, NULL, NULL);
        const mock_arr_t *disps;
        const mock_arr_t *props;
        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_std, sizeof(cfg_std), NULL);
        assert(advert_preflight(s_ref, 1) == 1);
        /* Update map_view + scale BEFORE /info publishes. */
        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_sync_cmp, sizeof(cfg_sync_cmp), NULL);
        alt_on_server_info(s_ref, info_ref);
        disps = (const mock_arr_t *)mock_get_child(info_ref, "displays");
        assert(disps && is_mock_arr(disps) && disps->count == 2);
        assert(mock_get_i64(disps->items[1], "widthPixels") == 1920 &&
               mock_get_i64(disps->items[1], "heightPixels") == 720);
        props = (const mock_arr_t *)mock_get_child(disps->items[1], "properties");
        assert(props && is_mock_arr(props) && props->count == 1);
        /* Once published, subsequent CMD_ALT_CFG does NOT mutate the published tree. */
        cfg_on_cmd(CMD_ALT_CFG, 0, cfg_std, sizeof(cfg_std), NULL);
        alt_on_server_info(s_ref, info_ref);
        disps = (const mock_arr_t *)mock_get_child(info_ref, "displays");
        assert(mock_get_i64(disps->items[1], "widthPixels") == 1920);
        advert_clear_for_session(s_ref);
        t_rel(info_ref);
    }

    /* Full advert_preflight -> alt_on_server_info dark-startup path */
    info = (mock_dict_t *)t_dictm(NULL, 0, NULL, NULL);
    pthread_mutex_lock(&advert_lock);
    g_alt_night_mode = 0;
    g_alt_night_dio_session = NULL;
    pthread_mutex_unlock(&advert_lock);
    assert(advert_preflight(s, 2) == 1);
    reset_recs();
    set_info_night(1);
    pthread_mutex_lock(&g_rec_lock);
    g_check_advert_lock_on_geti64 = 1;
    g_geti64_saw_advert_locked = 0;
    pthread_mutex_unlock(&g_rec_lock);
    alt_on_server_info(s, info);
    pthread_mutex_lock(&g_rec_lock);
    g_check_advert_lock_on_geti64 = 0;
    saw_locked = g_geti64_saw_advert_locked;
    pthread_mutex_unlock(&g_rec_lock);
    assert(saw_locked == 1);
    assert(alt_night_mode_get() == 1 && get_i64_bool_calls() == 0);
    assert(get_hist(hist) == 2 && hist[0].val == MOCK_TRUE && hist[1].val == MOCK_TRUE);

    /* Already published, no dio call yet: does not rewrite /info or displays */
    reset_recs();
    alt_on_server_info(s, info);
    assert(alt_night_mode_get() == 1 && get_rec(&g_rec_night).count == 0 && get_i64_bool_calls() == 0);

    /* Once dio sets mode for this session, stale /info top-level is overwritten */
    reset_recs();
    pthread_mutex_lock(&advert_lock);
    g_alt_night_mode = 0;
    g_alt_night_dio_session = s;
    ++g_alt_night_seq;
    pthread_mutex_unlock(&advert_lock);
    alt_on_server_info(s, info);
    rn = get_rec(&g_rec_night);
    assert(alt_night_mode_get() == 0 && get_i64_bool_calls() == 0);
    assert(rn.count == 1 && rn.dict == info && rn.val == MOCK_FALSE);

    /* Unpublished advert when dio already set mode -> both top-level and displays updated */
    d0 = (mock_dict_t *)t_dictm(NULL, 0, NULL, NULL);
    d1 = (mock_dict_t *)t_dictm(NULL, 0, NULL, NULL);
    displays = (mock_arr_t *)t_arrm(NULL, 0, NULL);
    t_arrapp(displays, d0);
    t_arrapp(displays, d1);
    reset_recs();
    set_advert_state(s, displays, (void *)5, (void *)7, 1, 0);
    alt_on_server_info(s, info);
    assert(alt_night_mode_get() == 0 && get_i64_bool_calls() == 0);
    assert(get_hist(hist) == 3);
    assert(hist[0].dict == info && hist[0].val == MOCK_FALSE);
    assert(hist[1].dict == d0 && hist[1].val == MOCK_FALSE);
    assert(hist[2].dict == d1 && hist[2].val == MOCK_FALSE);

    /* set_bool failure during dio top-level rewrite does not crash or write */
    reset_recs();
    set_fail_str_key("nightMode");
    alt_on_server_info(s, info);
    set_fail_str_key(NULL);
    assert(get_rec(&g_rec_night).count == 0);

    /* Teardown clears dio ownership so next session seeds again */
    advert_clear_for_session(s);
    assert(dio_session_get() == NULL);
    reset_recs();
    set_advert_state(s, displays, (void *)5, (void *)7, 1, 1);
    alt_on_server_info(s, info);
    assert(alt_night_mode_get() == 1 && get_i64_bool_calls() == 0);
    advert_clear_for_session(s);
    t_rel(info);
    t_rel(displays);
    t_rel(d0);
    t_rel(d1);
    assert(live_dicts_get() == 0);

    test_cluster_dict_and_modernize();
    test_set_bool_fallbacks();
    test_set_night_and_sync();
    assert(live_dicts_get() == 0);
    puts("altscreen_night_test: cf_init, preflight, /info seeding, CFBoolean, fallback, lock, seq, refs & race PASS");
    return 0;
}
