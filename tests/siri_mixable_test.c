/*
 * Host unit tests for hook/siri/siri_mixable_hook.c.
 *
 * Exercises env-mode parsing, 'zll ' / enhancedSiriParameters detection,
 * /info enhancedSiriInfo + extendedFeatures copy-on-write injection,
 * control-SETUP enabledFeatures negotiation gating, and teardown cleanup
 * against a lightweight in-memory CoreFoundation mock.
 */

#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Intercept dlsym inside the included production module. */
static void *test_dlsym(void *handle, const char *symbol);
#define dlsym test_dlsym

/* Silence logging during host tests. */
#define ENABLE_LOGGING 0
#define HOOK_WIRELESS 0
#define SIRI_MIXABLE_DEFAULT_ENV NULL

#include "siri/siri_mixable_hook.c"
#undef dlsym

/* ── Minimal in-memory CoreFoundation mock ───────────────────────────────── */

enum {
    MOCK_CF_STRING = 1,
    MOCK_CF_ARRAY = 2,
    MOCK_CF_DICT = 3,
    MOCK_CF_BOOL = 4,
    MOCK_CF_INT64 = 5
};

typedef struct mock_cf_obj {
    unsigned long type_id;
    int refcount;
    char str[128];
    struct mock_cf_obj *items[16];
    long count;
    char keys[16][64];
    struct mock_cf_obj *vals[16];
    long dict_count;
    int bool_val;
    int64_t int_val;
} mock_cf_obj_t;

static mock_cf_obj_t g_mock_false_obj = { MOCK_CF_BOOL, 1, "", {0}, 0, {{0}}, {0}, 0, 0, 0 };
static const void *g_mock_kCFBooleanFalse = &g_mock_false_obj;
static int g_mock_arr_cb;
static int g_mock_dict_key_cb;
static int g_mock_dict_val_cb;

static mock_cf_obj_t *mock_alloc(unsigned long type_id)
{
    mock_cf_obj_t *o = (mock_cf_obj_t *)calloc(1, sizeof(*o));
    assert(o != NULL);
    o->type_id = type_id;
    o->refcount = 1;
    return o;
}

static void mock_retain(const void *p)
{
    mock_cf_obj_t *o = (mock_cf_obj_t *)p;
    if (!o || o == &g_mock_false_obj) return;
    o->refcount++;
}

static void mock_release(const void *p)
{
    mock_cf_obj_t *o = (mock_cf_obj_t *)p;
    long i;
    if (!o || o == &g_mock_false_obj) return;
    assert(o->refcount > 0);
    o->refcount--;
    if (o->refcount > 0) return;
    if (o->type_id == MOCK_CF_ARRAY) {
        for (i = 0; i < o->count; ++i) mock_release(o->items[i]);
    } else if (o->type_id == MOCK_CF_DICT) {
        for (i = 0; i < o->dict_count; ++i) mock_release(o->vals[i]);
    }
    free(o);
}

static void *mock_str_create(void *alloc, const char *cstr, uint32_t enc)
{
    mock_cf_obj_t *o;
    (void)alloc;
    assert(enc == SIRI_CFENC_UTF8);
    o = mock_alloc(MOCK_CF_STRING);
    safe_strcpy(o->str, cstr, sizeof(o->str));
    return o;
}

static int mock_str_get(const void *p, char *buf, long size, uint32_t enc)
{
    const mock_cf_obj_t *o = (const mock_cf_obj_t *)p;
    (void)enc;
    if (!o || o->type_id != MOCK_CF_STRING || !buf || size <= 0) return 0;
    safe_strcpy(buf, o->str, (size_t)size);
    return 1;
}

static unsigned long mock_get_type_id(const void *p)
{
    const mock_cf_obj_t *o = (const mock_cf_obj_t *)p;
    return o ? o->type_id : 0;
}

static unsigned long mock_array_type_id(void) { return MOCK_CF_ARRAY; }
static unsigned long mock_string_type_id(void) { return MOCK_CF_STRING; }
static unsigned long mock_dict_type_id(void) { return MOCK_CF_DICT; }

static void *mock_dict_create(void *alloc, long cap, const void *kcb, const void *vcb)
{
    (void)alloc;
    (void)cap;
    assert(kcb == &g_mock_dict_key_cb);
    assert(vcb == &g_mock_dict_val_cb);
    return mock_alloc(MOCK_CF_DICT);
}

static const void *mock_dict_get(const void *dp, const void *kp)
{
    const mock_cf_obj_t *d = (const mock_cf_obj_t *)dp;
    const mock_cf_obj_t *k = (const mock_cf_obj_t *)kp;
    long i;
    if (!d || d->type_id != MOCK_CF_DICT || !k || k->type_id != MOCK_CF_STRING) return NULL;
    for (i = 0; i < d->dict_count; ++i) {
        if (strcmp(d->keys[i], k->str) == 0) return d->vals[i];
    }
    return NULL;
}

static void mock_dict_set(void *dp, const void *kp, const void *vp)
{
    mock_cf_obj_t *d = (mock_cf_obj_t *)dp;
    const mock_cf_obj_t *k = (const mock_cf_obj_t *)kp;
    long i;
    assert(d && d->type_id == MOCK_CF_DICT);
    assert(k && k->type_id == MOCK_CF_STRING);
    for (i = 0; i < d->dict_count; ++i) {
        if (strcmp(d->keys[i], k->str) == 0) {
            mock_retain(vp);
            mock_release(d->vals[i]);
            d->vals[i] = (mock_cf_obj_t *)vp;
            return;
        }
    }
    assert(d->dict_count < 16);
    safe_strcpy(d->keys[d->dict_count], k->str, sizeof(d->keys[0]));
    mock_retain(vp);
    d->vals[d->dict_count] = (mock_cf_obj_t *)vp;
    d->dict_count++;
}

static void mock_dict_set_int64(void *dp, const void *kp, int64_t val)
{
    mock_cf_obj_t *num = mock_alloc(MOCK_CF_INT64);
    num->int_val = val;
    mock_dict_set(dp, kp, num);
    mock_release(num);
}

static int64_t mock_dict_get_int64(const void *dp, const void *kp, int32_t *out_err)
{
    const mock_cf_obj_t *v = (const mock_cf_obj_t *)mock_dict_get(dp, kp);
    if (!v || v->type_id != MOCK_CF_INT64) {
        if (out_err) *out_err = -6727;
        return 0;
    }
    if (out_err) *out_err = 0;
    return v->int_val;
}

static void *mock_arr_create(void *alloc, long cap, const void *cb)
{
    (void)alloc;
    (void)cap;
    assert(cb == &g_mock_arr_cb);
    return mock_alloc(MOCK_CF_ARRAY);
}

static long mock_arr_count(const void *ap)
{
    const mock_cf_obj_t *a = (const mock_cf_obj_t *)ap;
    assert(a && a->type_id == MOCK_CF_ARRAY);
    return a->count;
}

static const void *mock_arr_at(const void *ap, long idx)
{
    const mock_cf_obj_t *a = (const mock_cf_obj_t *)ap;
    assert(a && a->type_id == MOCK_CF_ARRAY && idx >= 0 && idx < a->count);
    return a->items[idx];
}

static void mock_arr_append(void *ap, const void *vp)
{
    mock_cf_obj_t *a = (mock_cf_obj_t *)ap;
    assert(a && a->type_id == MOCK_CF_ARRAY && a->count < 16);
    mock_retain(vp);
    a->items[a->count++] = (mock_cf_obj_t *)vp;
}

static void *test_dlsym(void *handle, const char *symbol)
{
    (void)handle;
    if (!strcmp(symbol, "CFStringCreateWithCString")) return (void *)(uintptr_t)mock_str_create;
    if (!strcmp(symbol, "CFStringGetCString")) return (void *)(uintptr_t)mock_str_get;
    if (!strcmp(symbol, "CFRelease")) return (void *)(uintptr_t)mock_release;
    if (!strcmp(symbol, "CFGetTypeID")) return (void *)(uintptr_t)mock_get_type_id;
    if (!strcmp(symbol, "CFArrayGetTypeID")) return (void *)(uintptr_t)mock_array_type_id;
    if (!strcmp(symbol, "CFStringGetTypeID")) return (void *)(uintptr_t)mock_string_type_id;
    if (!strcmp(symbol, "CFDictionaryGetTypeID")) return (void *)(uintptr_t)mock_dict_type_id;
    if (!strcmp(symbol, "CFDictionaryCreateMutable")) return (void *)(uintptr_t)mock_dict_create;
    if (!strcmp(symbol, "CFDictionaryGetValue")) return (void *)(uintptr_t)mock_dict_get;
    if (!strcmp(symbol, "CFDictionarySetValue")) return (void *)(uintptr_t)mock_dict_set;
    if (!strcmp(symbol, "CFDictionarySetInt64")) return (void *)(uintptr_t)mock_dict_set_int64;
    if (!strcmp(symbol, "CFDictionaryGetInt64")) return (void *)(uintptr_t)mock_dict_get_int64;
    if (!strcmp(symbol, "CFArrayCreateMutable")) return (void *)(uintptr_t)mock_arr_create;
    if (!strcmp(symbol, "CFArrayGetCount")) return (void *)(uintptr_t)mock_arr_count;
    if (!strcmp(symbol, "CFArrayGetValueAtIndex")) return (void *)(uintptr_t)mock_arr_at;
    if (!strcmp(symbol, "CFArrayAppendValue")) return (void *)(uintptr_t)mock_arr_append;
    if (!strcmp(symbol, "kCFTypeArrayCallBacks")) return &g_mock_arr_cb;
    if (!strcmp(symbol, "kCFTypeDictionaryKeyCallBacks")) return &g_mock_dict_key_cb;
    if (!strcmp(symbol, "kCFTypeDictionaryValueCallBacks")) return &g_mock_dict_val_cb;
    if (!strcmp(symbol, "kCFBooleanFalse")) return (void *)&g_mock_kCFBooleanFalse;
    return NULL;
}

static const void *dict_get_cstr(const void *dict, const char *key_name)
{
    void *k = mock_str_create(NULL, key_name, SIRI_CFENC_UTF8);
    const void *v = mock_dict_get(dict, k);
    mock_release(k);
    return v;
}

static void arr_add_cstr(void *arr, const char *s)
{
    void *str = mock_str_create(NULL, s, SIRI_CFENC_UTF8);
    mock_arr_append(arr, str);
    mock_release(str);
}

/* ── Test cases ──────────────────────────────────────────────────────────── */

static void test_parse_mode(void)
{
    assert(siri_mixable_parse_mode(NULL) == SIRI_MIXABLE_MODE_PROBE);
    assert(siri_mixable_parse_mode("") == SIRI_MIXABLE_MODE_PROBE);
    assert(siri_mixable_parse_mode("0") == SIRI_MIXABLE_MODE_PROBE);
    assert(siri_mixable_parse_mode("false") == SIRI_MIXABLE_MODE_PROBE);
    assert(siri_mixable_parse_mode("off") == SIRI_MIXABLE_MODE_PROBE);
    assert(siri_mixable_parse_mode("bogus") == SIRI_MIXABLE_MODE_PROBE);

    assert(siri_mixable_parse_mode("info") == SIRI_MIXABLE_MODE_INFO_ONLY);
    assert(siri_mixable_parse_mode("INFO") == SIRI_MIXABLE_MODE_INFO_ONLY);

    assert(siri_mixable_parse_mode("1") == SIRI_MIXABLE_MODE_NEGOTIATE);
    assert(siri_mixable_parse_mode("true") == SIRI_MIXABLE_MODE_NEGOTIATE);
    assert(siri_mixable_parse_mode("YES") == SIRI_MIXABLE_MODE_NEGOTIATE);
    assert(siri_mixable_parse_mode("on") == SIRI_MIXABLE_MODE_NEGOTIATE);
}

static void test_zll_matching(void)
{
    const uint8_t zll_body[] = "bplist00\x01" "enhancedSiriParameters\x02" "bufferSizeMs";
    const uint8_t normal_body[] = "bplist00\x01" "requestUI\x02" "url";

    assert(siri_mixable_match_zll_request("/zll", 4, NULL, 0) == 1);
    assert(siri_mixable_match_zll_request("/ZLL/params", 11, NULL, 0) == 1);
    assert(siri_mixable_match_zll_request("/command", 8, zll_body, sizeof(zll_body) - 1) == 1);

    assert(siri_mixable_match_zll_request("/command", 8, normal_body, sizeof(normal_body) - 1) == 0);
    assert(siri_mixable_match_zll_request("/info", 5, NULL, 0) == 0);
    assert(siri_mixable_match_zll_request(NULL, 0, NULL, 0) == 0);
}

static void test_probe_mode_is_readonly(void)
{
    void *info = mock_dict_create(NULL, 0, &g_mock_dict_key_cb, &g_mock_dict_val_cb);
    void *req = mock_dict_create(NULL, 0, &g_mock_dict_key_cb, &g_mock_dict_val_cb);
    void *resp = mock_dict_create(NULL, 0, &g_mock_dict_key_cb, &g_mock_dict_val_cb);
    void *req_feats = mock_arr_create(NULL, 0, &g_mock_arr_cb);
    void *k_feats = mock_str_create(NULL, "features", SIRI_CFENC_UTF8);
    hook_setup_ctx_t ctx;

    unsetenv("CARPLAY_SIRI_MIXABLE");
    siri_mixable_module_def.airplay.on_server_info((void *)0x1000, info);
    assert(dict_get_cstr(info, "enhancedSiriInfo") == NULL);
    assert(dict_get_cstr(info, "extendedFeatures") == NULL);

    arr_add_cstr(req_feats, "altScreen");
    arr_add_cstr(req_feats, "enhancedSiri");
    mock_dict_set(req, k_feats, req_feats);

    memset(&ctx, 0, sizeof(ctx));
    ctx.session = (void *)0x1000;
    ctx.request = req;
    ctx.response = resp;
    ctx.sequence = 1;
    ctx.result = 0;

    siri_mixable_module_def.airplay.on_setup_response(&ctx);
    assert(dict_get_cstr(resp, "enabledFeatures") == NULL);
    assert(g_negotiated_session == NULL);

    mock_release(k_feats);
    mock_release(req_feats);
    mock_release(resp);
    mock_release(req);
    mock_release(info);
}

static void test_info_only_mode(void)
{
    void *info = mock_dict_create(NULL, 0, &g_mock_dict_key_cb, &g_mock_dict_val_cb);
    void *orig_ext = mock_arr_create(NULL, 0, &g_mock_arr_cb);
    void *k_ext = mock_str_create(NULL, "extendedFeatures", SIRI_CFENC_UTF8);
    const void *siri_dict;
    const void *new_ext;
    const void *langs;

    setenv("CARPLAY_SIRI_MIXABLE", "info", 1);

    arr_add_cstr(orig_ext, "altScreen");
    arr_add_cstr(orig_ext, "viewAreas");
    mock_dict_set(info, k_ext, orig_ext);

    siri_mixable_module_def.airplay.on_server_info((void *)0x2000, info);

    /* Original retained array from altscreen must not be mutated in place. */
    assert(mock_arr_count(orig_ext) == 2);

    new_ext = dict_get_cstr(info, "extendedFeatures");
    assert(new_ext != NULL && new_ext != orig_ext);
    assert(mock_arr_count(new_ext) == 3);
    assert(cf_array_contains_cstr(new_ext, "altScreen") == 1);
    assert(cf_array_contains_cstr(new_ext, "viewAreas") == 1);
    assert(cf_array_contains_cstr(new_ext, "enhancedSiri") == 1);

    siri_dict = dict_get_cstr(info, "enhancedSiriInfo");
    assert(siri_dict != NULL);
    assert(dict_get_cstr(siri_dict, "enhancedSiriVoice") == g_mock_kCFBooleanFalse);
    assert(dict_get_cstr(siri_dict, "enhancedSiriNotMixable") == g_mock_kCFBooleanFalse);
    langs = dict_get_cstr(siri_dict, "voiceModelSupportedLanguages");
    assert(langs != NULL && mock_arr_count(langs) == 0);

    /* Calling again must not duplicate enhancedSiri or type 106/107 entries. */
    siri_mixable_module_def.airplay.on_server_info((void *)0x2000, info);
    assert(mock_arr_count(dict_get_cstr(info, "extendedFeatures")) == 3);
    {
        const void *fmts = dict_get_cstr(info, "audioFormats");
        const void *lats = dict_get_cstr(info, "audioLatencies");
        const void *e106;
        const void *e107;
        int64_t val = 0;

        assert(fmts != NULL && mock_arr_count(fmts) == 2);
        e106 = mock_arr_at(fmts, 0);
        e107 = mock_arr_at(fmts, 1);
        assert(cf_dict_get_int64_opt(e106, "type", &val) && val == SIRI_STREAM_TYPE_AUX);
        assert(cf_dict_get_int64_opt(e106, "audioOutputFormats", &val) &&
               val == SIRI_AUX_FORMAT_PCM_24K_MONO);
        assert(cf_dict_get_int64_opt(e107, "type", &val) && val == SIRI_STREAM_TYPE_OOVC);
        assert(cf_dict_get_int64_opt(e107, "audioInputFormats", &val) &&
               val == SIRI_AUX_FORMAT_PCM_24K_MONO);

        assert(lats != NULL && mock_arr_count(lats) == 2);
        e106 = mock_arr_at(lats, 0);
        e107 = mock_arr_at(lats, 1);
        assert(cf_dict_get_int64_opt(e106, "type", &val) && val == SIRI_STREAM_TYPE_AUX);
        assert(cf_dict_get_int64_opt(e106, "outputLatencyMicros", &val) &&
               val == SIRI_AUX_LATENCY_US);
        assert(cf_dict_get_int64_opt(e107, "type", &val) && val == SIRI_STREAM_TYPE_OOVC);
        assert(cf_dict_get_int64_opt(e107, "inputLatencyMicros", &val) &&
               val == SIRI_AUX_LATENCY_US);
    }

    /* Control SETUP must NOT negotiate enhancedSiri in info-only mode. */
    {
        void *req = mock_dict_create(NULL, 0, &g_mock_dict_key_cb, &g_mock_dict_val_cb);
        void *resp = mock_dict_create(NULL, 0, &g_mock_dict_key_cb, &g_mock_dict_val_cb);
        void *req_feats = mock_arr_create(NULL, 0, &g_mock_arr_cb);
        void *k_feats = mock_str_create(NULL, "features", SIRI_CFENC_UTF8);
        hook_setup_ctx_t ctx;

        arr_add_cstr(req_feats, "enhancedSiri");
        mock_dict_set(req, k_feats, req_feats);
        memset(&ctx, 0, sizeof(ctx));
        ctx.session = (void *)0x2000;
        ctx.request = req;
        ctx.response = resp;
        ctx.sequence = 2;
        siri_mixable_module_def.airplay.on_setup_response(&ctx);
        assert(dict_get_cstr(resp, "enabledFeatures") == NULL);
        assert(g_negotiated_session == NULL);

        mock_release(k_feats);
        mock_release(req_feats);
        mock_release(resp);
        mock_release(req);
    }

    mock_release(k_ext);
    mock_release(orig_ext);
    mock_release(info);
}

static void test_negotiate_mode_and_teardown(void)
{
    void *req = mock_dict_create(NULL, 0, &g_mock_dict_key_cb, &g_mock_dict_val_cb);
    void *resp = mock_dict_create(NULL, 0, &g_mock_dict_key_cb, &g_mock_dict_val_cb);
    void *req_feats = mock_arr_create(NULL, 0, &g_mock_arr_cb);
    void *resp_enab = mock_arr_create(NULL, 0, &g_mock_arr_cb);
    void *k_feats = mock_str_create(NULL, "features", SIRI_CFENC_UTF8);
    void *k_enab = mock_str_create(NULL, "enabledFeatures", SIRI_CFENC_UTF8);
    hook_setup_ctx_t ctx;
    const void *final_enab;

    setenv("CARPLAY_SIRI_MIXABLE", "1", 1);

    /* Case 1: phone does NOT propose enhancedSiri -> must not add it. */
    arr_add_cstr(req_feats, "altScreen");
    arr_add_cstr(resp_enab, "altScreen");
    mock_dict_set(req, k_feats, req_feats);
    mock_dict_set(resp, k_enab, resp_enab);

    memset(&ctx, 0, sizeof(ctx));
    ctx.session = (void *)0x3000;
    ctx.request = req;
    ctx.response = resp;
    ctx.sequence = 3;
    siri_mixable_module_def.airplay.on_setup_response(&ctx);
    final_enab = dict_get_cstr(resp, "enabledFeatures");
    assert(mock_arr_count(final_enab) == 1);
    assert(cf_array_contains_cstr(final_enab, "enhancedSiri") == 0);
    assert(g_negotiated_session == NULL);

    /* Case 2: phone proposes enhancedSiri, but setup->result != 0 -> must not add. */
    arr_add_cstr(req_feats, "enhancedSiri");
    ctx.result = -6705;
    siri_mixable_module_def.airplay.on_setup_response(&ctx);
    final_enab = dict_get_cstr(resp, "enabledFeatures");
    assert(cf_array_contains_cstr(final_enab, "enhancedSiri") == 0);
    assert(g_negotiated_session == NULL);

    /* Case 3: phone proposes enhancedSiri and result == 0 -> merged & tracked. */
    ctx.result = 0;
    siri_mixable_module_def.airplay.on_setup_response(&ctx);
    final_enab = dict_get_cstr(resp, "enabledFeatures");
    assert(mock_arr_count(final_enab) == 2);
    assert(cf_array_contains_cstr(final_enab, "altScreen") == 1);
    assert(cf_array_contains_cstr(final_enab, "enhancedSiri") == 1);
    assert(g_negotiated_session == (void *)0x3000);

    /* Partial stream teardown (request != NULL) preserves control session state. */
    siri_mixable_module_def.airplay.on_teardown((void *)0x3000, req, 0);
    assert(g_negotiated_session == (void *)0x3000);

    /* Full teardown (request == NULL) clears negotiated session. */
    siri_mixable_module_def.airplay.on_teardown((void *)0x3000, NULL, 0);
    assert(g_negotiated_session == NULL);

    mock_release(k_enab);
    mock_release(k_feats);
    mock_release(resp_enab);
    mock_release(req_feats);
    mock_release(resp);
    mock_release(req);
    unsetenv("CARPLAY_SIRI_MIXABLE");
}

static void test_zll_dump(void)
{
    const uint8_t payload[] = "bplist00\x01" "enhancedSiriParameters\x02" "bufferSizeMs";
    const size_t payload_len = sizeof(payload) - 1;
    char tmp_path[] = "/tmp/siri_zll_test_XXXXXX";
    uint8_t readback[128];
    int fd;
    ssize_t n;

    assert(siri_mixable_write_zll_dump(NULL, payload, payload_len) == 0);
    assert(siri_mixable_write_zll_dump(tmp_path, NULL, payload_len) == 0);
    assert(siri_mixable_write_zll_dump(tmp_path, payload, 0) == 0);

    fd = mkstemp(tmp_path);
    assert(fd >= 0);
    close(fd);

    assert(siri_mixable_write_zll_dump(tmp_path, payload, payload_len) == 1);

    fd = open(tmp_path, O_RDONLY);
    assert(fd >= 0);
    n = read(fd, readback, sizeof(readback));
    close(fd);
    unlink(tmp_path);

    assert(n == (ssize_t)payload_len);
    assert(memcmp(readback, payload, payload_len) == 0);
}

static void test_aux_stream_setup_probe(void)
{
    void *req = mock_dict_create(NULL, 0, &g_mock_dict_key_cb, &g_mock_dict_val_cb);
    void *resp = mock_dict_create(NULL, 0, &g_mock_dict_key_cb, &g_mock_dict_val_cb);
    void *streams = mock_arr_create(NULL, 0, &g_mock_arr_cb);
    void *s106 = mock_dict_create(NULL, 0, &g_mock_dict_key_cb, &g_mock_dict_val_cb);
    void *s107 = mock_dict_create(NULL, 0, &g_mock_dict_key_cb, &g_mock_dict_val_cb);
    void *k_streams = mock_str_create(NULL, "streams", SIRI_CFENC_UTF8);
    hook_setup_ctx_t ctx;
    int has106 = 0, has107 = 0;

    assert(siri_cf_init() == 1);
    cf_dict_set_int64(s106, "type", SIRI_STREAM_TYPE_AUX);
    cf_dict_set_cstr(s106, "audioType", SIRI_AUX_AUDIO_TYPE);
    cf_dict_set_int64(s106, "audioFormat", SIRI_AUX_FORMAT_PCM_24K_MONO);
    cf_dict_set_int64(s106, "ct", 1);
    cf_dict_set_int64(s106, "spf", 480);

    cf_dict_set_int64(s107, "type", SIRI_STREAM_TYPE_OOVC);
    cf_dict_set_cstr(s107, "audioType", SIRI_AUX_AUDIO_TYPE);
    cf_dict_set_int64(s107, "audioFormat", SIRI_AUX_FORMAT_PCM_24K_MONO);

    mock_arr_append(streams, s106);
    mock_arr_append(streams, s107);
    mock_dict_set(req, k_streams, streams);

    memset(&ctx, 0, sizeof(ctx));
    ctx.session = (void *)0x4000;
    ctx.request = req;
    ctx.response = resp;
    ctx.sequence = 7;
    ctx.result = 0;

    uint16_t port107 = 0;

    siri_mixable_module_def.airplay.on_setup_request(&ctx);
    siri_mixable_module_def.airplay.on_setup_response(&ctx);
    siri_inspect_setup_streams(req, 7, &has106, &has107, &port107, NULL, NULL, 0);
    assert(has106 == 1 && has107 == 1 && port107 == 0);
    assert(dict_get_cstr(resp, "streams") == NULL);

    /* In NEGOTIATE mode, 106 and 107 receive UDP dataPort and streamID. */
    setenv("CARPLAY_SIRI_MIXABLE", "1", 1);
    siri_mixable_module_def.airplay.on_setup_response(&ctx);
    {
        const void *rstreams = dict_get_cstr(resp, "streams");
        const void *r106;
        const void *r107;
        int64_t t = 0, dp = 0, sid = 0;

        assert(rstreams != NULL && mock_arr_count(rstreams) == 2);
        r106 = mock_arr_at(rstreams, 0);
        r107 = mock_arr_at(rstreams, 1);

        assert(cf_dict_get_int64_opt(r106, "type", &t) && t == SIRI_STREAM_TYPE_AUX);
        assert(cf_dict_get_int64_opt(r106, "dataPort", &dp) && dp > 0);
        assert(cf_dict_get_int64_opt(r106, "streamID", &sid) && sid != 0);

        assert(cf_dict_get_int64_opt(r107, "type", &t) && t == SIRI_STREAM_TYPE_OOVC);
        assert(cf_dict_get_int64_opt(r107, "dataPort", &dp) && dp > 0);
        assert(cf_dict_get_int64_opt(r107, "streamID", &sid) && sid != 0);
    }
    siri_mixable_module_def.airplay.on_teardown((void *)0x4000, NULL, 0);
    assert(g_stream_106.active == 0 && g_stream_107.active == 0);
    unsetenv("CARPLAY_SIRI_MIXABLE");

    mock_release(k_streams);
    mock_release(s107);
    mock_release(s106);
    mock_release(streams);
    mock_release(resp);
    mock_release(req);
}

static void test_mic_gate_and_gain(void)
{
    siri_mic_gate_t g;
    int16_t raw[256];
    int16_t out[256];
    int f;

    unsetenv("CARPLAY_SIRI_MIC_GATE_THRESHOLD");
    unsetenv("CARPLAY_SIRI_MIC_GAIN_Q15");
    siri_mic_gate_init(&g);
    assert(g.threshold == 550 && g.gain_q15 == 24576);
    assert(g.floor_q15 == (24576 / 3));

    /* Below threshold (cabin/ducked radio ~470): stays attenuated at floor (-10 dB below open). */
    for (int i = 0; i < 256; ++i) {
        raw[i] = (i & 1) ? 470 : -470;
        out[i] = 16000;
    }
    siri_mic_gate_process(&g, raw, out, 256);
    assert(g.cur_q15 == g.floor_q15);
    assert(out[0] == ((16000 * g.floor_q15) >> 15));

    /* Speech above threshold (3000): opens immediately to -2.5 dB open gain. */
    raw[10] = 3000;
    for (int i = 0; i < 256; ++i)
        out[i] = 16000;
    siri_mic_gate_process(&g, raw, out, 256);
    assert(g.cur_q15 == 24576);
    assert(out[0] == 12000);

    /* Hold keeps gate open for 25 frames (~400 ms) after speech stops, then ramps smoothly. */
    raw[10] = 200;
    for (f = 0; f < 25; ++f) {
        for (int i = 0; i < 256; ++i)
            out[i] = 16000;
        siri_mic_gate_process(&g, raw, out, 256);
        assert(g.cur_q15 == 24576);
    }
    for (f = 0; f < 12; ++f) {
        for (int i = 0; i < 256; ++i)
            out[i] = 16000;
        siri_mic_gate_process(&g, raw, out, 256);
    }
    assert(g.cur_q15 == g.floor_q15);

    /* Threshold=0 disables gate while keeping configured gain. */
    setenv("CARPLAY_SIRI_MIC_GATE_THRESHOLD", "0", 1);
    setenv("CARPLAY_SIRI_MIC_GAIN_Q15", "32768", 1);
    siri_mic_gate_init(&g);
    for (int i = 0; i < 256; ++i)
        out[i] = 12345;
    siri_mic_gate_process(&g, raw, out, 256);
    assert(out[0] == 12345);

    /* Active 106 TTS mutes 107 output to prevent Siri self-barge-in. */
    {
        int16_t tts[64];
        memset(tts, 0, sizeof(tts));
        tts[0] = 2000;
        siri_aux_track_tts(tts, 64);
        assert(siri_aux_tts_is_active() == 1);
        for (int i = 0; i < 256; ++i)
            out[i] = 12345;
        siri_mic_gate_process(&g, raw, out, 256);
        assert(out[0] == 0 && g.cur_q15 == 0);
        pthread_mutex_lock(&g_lock);
        g_aux_tts_until_ms = 0;
        pthread_mutex_unlock(&g_lock);
        assert(siri_aux_tts_is_active() == 0);
    }

    unsetenv("CARPLAY_SIRI_MIC_GATE_THRESHOLD");
    unsetenv("CARPLAY_SIRI_MIC_GAIN_Q15");
}

int main(void)
{
    test_parse_mode();
    test_zll_matching();
    test_zll_dump();
    test_probe_mode_is_readonly();
    test_info_only_mode();
    test_negotiate_mode_and_teardown();
    test_aux_stream_setup_probe();
    test_mic_gate_and_gain();
    puts("OK");
    return 0;
}
