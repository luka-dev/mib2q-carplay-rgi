/* Host unit test for hook/applinks/applinks_hook.c and coverart_stream setup_type=8 demux. */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "applinks/applinks_hook.h"
#include "coverart/coverart_hook.h"
#include "coverart/coverart_stream.h"

/* ---- Framework / CoverArt stubs ---- */
static pthread_mutex_t g_stub_lock = PTHREAD_MUTEX_INITIALIZER;

void bus_set_sticky(uint16_t t, bool s) { (void)t; (void)s; }
static bus_handler_t g_cmd_cb;
hook_result_t bus_on(uint16_t t, bus_handler_t h, void* u) {
    (void)u;
    if (t == CMD_APPLINKS_REFRESH) g_cmd_cb = h;
    return HOOK_OK;
}
void bus_off(uint16_t t) { (void)t; g_cmd_cb = NULL; }

static uint16_t g_bus_msgs[64];
static int g_bus_msg_count = 0;
static int g_catalog_frame_count = 0;
static int g_icon_evt_count = 0;
static size_t g_max_catalog_frame_len = 0;
static char g_last_catalog[65536];
static char g_last_icon_evt[1024];

static void append_kv(char* dst, size_t cap, const char* k, const char* v) {
    size_t cur = strlen(dst);
    if (cur + 4 >= cap) return;
    snprintf(dst + cur, cap - cur, "%s=%s\n", k, v ? v : "");
}

hook_result_t bus_text_begin_heap(bus_text_builder_t* b, const char* o, uint32_t c) {
    (void)o;
    uint32_t cap = c ? c : 65536u;
    memset(b, 0, sizeof(*b));
    b->buf = (uint8_t*)malloc(cap);
    assert(b->buf != NULL);
    b->buf[0] = 0;
    b->cap = cap;
    b->own_buf = true;
    return HOOK_OK;
}
void bus_text_begin_with(bus_text_builder_t* b, const char* o, uint8_t* buf, uint32_t cap) {
    (void)o;
    memset(b, 0, sizeof(*b));
    b->buf = buf;
    b->cap = cap;
    if (cap) buf[0] = 0;
}
void bus_text_int(bus_text_builder_t* b, const char* k, int64_t v) {
    char tmp[32];
    snprintf(tmp, sizeof(tmp), "%lld", (long long)v);
    append_kv((char*)b->buf, b->cap, k, tmp);
}
void bus_text_str(bus_text_builder_t* b, const char* k, const char* v) {
    append_kv((char*)b->buf, b->cap, k, v);
}
hook_result_t bus_send_text(uint16_t t, uint8_t f, bus_text_builder_t* b) {
    (void)f;
    pthread_mutex_lock(&g_stub_lock);
    if (g_bus_msg_count < 64) g_bus_msgs[g_bus_msg_count++] = t;
    if (t == EVT_APPLINKS_CATALOG) {
        size_t flen = strlen((const char*)b->buf);
        if (flen > g_max_catalog_frame_len) g_max_catalog_frame_len = flen;
        assert(flen < 65536u);
        snprintf(g_last_catalog, sizeof(g_last_catalog), "%s", (const char*)b->buf);
        g_catalog_frame_count++;
    }
    if (t == EVT_APPLINKS_ICON) {
        snprintf(g_last_icon_evt, sizeof(g_last_icon_evt), "%s", (const char*)b->buf);
        g_icon_evt_count++;
    }
    pthread_mutex_unlock(&g_stub_lock);
    if (b->own_buf) { free(b->buf); b->buf = NULL; }
    return HOOK_OK;
}

static coverart_typed_file_cb_t g_typed_cb;
static void* g_typed_ctx;
void coverart_set_typed_file_cb(coverart_typed_file_cb_t cb, void* ctx) {
    g_typed_cb = cb;
    g_typed_ctx = ctx;
}
int hook_process_is_dio_manager(void) { return 1; }
void log_write(log_level_t level, const char* mod, const char* fmt, ...) { (void)level; (void)mod; (void)fmt; }

static uint16_t g_injected_msgs[64];
static uint8_t g_injected_payloads[64][256];
static size_t g_injected_lens[64];
static int g_injected_count = 0;
hook_result_t hook_inject_message(uint16_t msgid, const uint8_t* payload, size_t payload_len) {
    pthread_mutex_lock(&g_stub_lock);
    if (g_injected_count < 64) {
        g_injected_msgs[g_injected_count] = msgid;
        size_t c = payload_len < 256 ? payload_len : 256;
        if (c && payload) memcpy(g_injected_payloads[g_injected_count], payload, c);
        g_injected_lens[g_injected_count] = payload_len;
        g_injected_count++;
    }
    pthread_mutex_unlock(&g_stub_lock);
    return HOOK_OK;
}

/* ---------- Test helpers ---------- */

static size_t build_identify(uint8_t* buf, size_t cap) {
    static const uint16_t sent[] = { 0x5000, 0xAD00, 0xAD02, 0xAD03 };
    static const uint16_t recv[] = { 0x5001, 0xAD01, 0xAD04 };
    uint8_t sraw[sizeof(sent)], rraw[sizeof(recv)];
    for (size_t i = 0; i < 4; i++) write_be16(sraw + i * 2, sent[i]);
    for (size_t i = 0; i < 3; i++) write_be16(rraw + i * 2, recv[i]);
    uint8_t payload[64];
    size_t off = iap2_build_tlv(payload, sizeof(payload), 6, sraw, sizeof(sraw));
    off += iap2_build_tlv(payload + off, sizeof(payload) - off, 7, rraw, sizeof(rraw));
    return iap2_build_frame(buf, cap, 0x1D01, payload, off);
}

static size_t add_app_entry(uint8_t* out, size_t max, uint16_t idx, const char* bundle,
                            const char* name, uint16_t cat, const uint8_t* hash, size_t hlen) {
    uint8_t grp[512];
    size_t g = 0;
    uint8_t be[2];
    write_be16(be, idx);
    g += iap2_build_tlv(grp + g, sizeof(grp) - g, 0, be, 2);
    g += iap2_build_tlv_str(grp + g, sizeof(grp) - g, 1, bundle);
    g += iap2_build_tlv_str(grp + g, sizeof(grp) - g, 2, name);
    write_be16(be, cat);
    g += iap2_build_tlv(grp + g, sizeof(grp) - g, 3, be, 2);
    if (hash && hlen) g += iap2_build_tlv(grp + g, sizeof(grp) - g, 4, hash, hlen);
    return iap2_build_tlv(out, max, 1, grp, g);
}

static bool wait_for_int_at_least(const int* counter, int target) {
    struct timespec ts = { 0, 5000000L };
    for (int t = 0; t < 400; t++) {
        pthread_mutex_lock(&g_stub_lock);
        int v = *counter;
        pthread_mutex_unlock(&g_stub_lock);
        if (v >= target) return true;
        nanosleep(&ts, NULL);
    }
    return false;
}

static const char* typed_bundle_seen = NULL;
static char g_stream_bundle[128];
static size_t g_stream_len;
static int g_stream_cancels = 0;
static void test_typed_cb(uint8_t fid, uint16_t stype, const uint8_t* meta, size_t mlen,
                          const uint8_t* data, size_t len, void* ctx) {
    (void)fid; (void)ctx;
    assert(stype == COVERART_FILE_APPLINK_ICON);
    if (!data || len == 0) {
        g_stream_cancels++;
        return;
    }
    assert(applinks_extract_setup_bundle(meta, mlen, g_stream_bundle, sizeof(g_stream_bundle)));
    g_stream_len = len;
    typed_bundle_seen = g_stream_bundle;
}

static void test_coverart_stream_demux(void) {
    coverart_stream_t s;
    memset(&s, 0, sizeof(s));
    s.on_typed_file = test_typed_cb;

    /* Artwork transfer (type=2) */
    uint8_t art_setup[12] = { 1, 4, 0,0,0,0,0,0,0,4, 0, 2 };
    uint8_t art_data[6] = { 1, 0xC0, 0xFF, 0xD8, 0xFF, 0xE0 };
    /* AppLinks icon transfer (type=8) */
    const char* bid = "com.spotify.client";
    uint8_t ico_setup[128];
    size_t blen = strlen(bid) + 1;
    ico_setup[0] = 2; ico_setup[1] = 4;
    memset(ico_setup + 2, 0, 8);
    ico_setup[9] = 10; /* 10-byte PNG payload */
    ico_setup[10] = 0; ico_setup[11] = 8;
    write_be16(ico_setup + 12, (uint16_t)blen);
    memcpy(ico_setup + 14, bid, blen);
    uint8_t ico_data[12] = { 2, 0xC0, 137, 80, 78, 71, 13, 10, 26, 10, 1, 2 };

    uint8_t* out = NULL;
    size_t out_len = 0;
    coverart_stream_file(&s, art_setup, sizeof(art_setup), &out, &out_len);
    assert(out == NULL);
    coverart_stream_file(&s, ico_setup, 14 + blen, &out, &out_len);
    assert(out == NULL);
    coverart_stream_file(&s, ico_data, sizeof(ico_data), &out, &out_len);
    assert(out == NULL); /* type=8 must not leak into coverart artwork output */
    assert(typed_bundle_seen != NULL);
    assert(strcmp(g_stream_bundle, "com.spotify.client") == 0);
    assert(g_stream_len == 10);
    assert(g_stream_cancels == 0);

    /* Cancelled type=8 transfer must fire cancel notification (data=NULL, len=0). */
    ico_setup[0] = 3;
    coverart_stream_file(&s, ico_setup, 14 + blen, &out, &out_len);
    uint8_t ico_cancel[2] = { 3, 2 };
    coverart_stream_file(&s, ico_cancel, sizeof(ico_cancel), &out, &out_len);
    assert(g_stream_cancels == 1);

    coverart_stream_file(&s, art_data, sizeof(art_data), &out, &out_len);
    assert(out != NULL && out_len == 4 && out[0] == 0xFF && out[1] == 0xD8);
    free(out);
    coverart_stream_dispose(&s);
}

static bool is_valid_utf8(const char* s) {
    const unsigned char* p = (const unsigned char*)s;
    while (*p) {
        if (*p < 0x80) { p++; }
        else if ((*p & 0xE0) == 0xC0) {
            if ((p[1] & 0xC0) != 0x80) return false;
            p += 2;
        } else if ((*p & 0xF0) == 0xE0) {
            if ((p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80) return false;
            p += 3;
        } else if ((*p & 0xF8) == 0xF0) {
            if ((p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80 || (p[3] & 0xC0) != 0x80) return false;
            p += 4;
        } else {
            return false;
        }
    }
    return true;
}

static void test_protocol_helpers(void) {
    uint8_t buf[64];
    size_t n = applinks_build_start(buf, sizeof(buf), 0, 120);
    assert(n > 0);
    iap2_tlv_t t;
    assert(iap2_find_tlv(buf, n, 1, &t) && t.value_len == 2 && read_be16(t.value) == 0); /* max=0 */
    assert(iap2_find_tlv(buf, n, 2, &t) && t.value_len == 2 && read_be16(t.value) == 120);

    char b[64];
    uint8_t meta_le[32] = { 0x13, 0x00 }; /* len 19 LE for "com.spotify.client\0" */
    memcpy(meta_le + 2, "com.spotify.client", 19);
    assert(applinks_extract_setup_bundle(meta_le, 21, b, sizeof(b)));
    assert(strcmp(b, "com.spotify.client") == 0);
    assert(!applinks_sanitize_bundle("../etc/passwd", 13, b, sizeof(b)));
    assert(!applinks_sanitize_bundle(".", 1, b, sizeof(b)));
    assert(!applinks_sanitize_bundle(".hidden", 7, b, sizeof(b)));

    /* Chunked >32 apps update */
    applinks_catalog_t cat;
    memset(&cat, 0, sizeof(cat));
    uint8_t msg[8192];
    uint8_t state = 2, total_be[2];
    size_t off = iap2_build_tlv(msg, sizeof(msg), 0, &state, 1);
    write_be16(total_be, 40);
    off += iap2_build_tlv(msg + off, sizeof(msg) - off, 2, total_be, 2);
    for (uint16_t i = 0; i < 20; i++) {
        char bn[32], nm[32];
        snprintf(bn, sizeof(bn), "com.test.app%u", i);
        snprintf(nm, sizeof(nm), "App %u", i);
        off += add_app_entry(msg + off, sizeof(msg) - off, i, bn, nm, i == 0 ? 1 : 2, (const uint8_t*)"ABCD", 4);
    }
    bool done = false;
    assert(applinks_parse_update(&cat, msg, off, &done) && !done);

    off = 0;
    for (uint16_t i = 20; i < 40; i++) {
        char bn[32], nm[32];
        snprintf(bn, sizeof(bn), "com.test.app%u", i);
        snprintf(nm, sizeof(nm), "App %u", i);
        off += add_app_entry(msg + off, sizeof(msg) - off, i, bn, nm, 4, (const uint8_t*)"EFGH", 4);
    }
    assert(applinks_parse_update(&cat, msg, off, &done) && done);
    assert(cat.total == 40 && cat.received == 40 && strcmp(cat.apps[39].bundle, "com.test.app39") == 0);

    /* H2.9: malformed entry + same-total restart + UTF-8 truncation (H2.10) */
    memset(&cat, 0, sizeof(cat));
    off = iap2_build_tlv(msg, sizeof(msg), 0, &state, 1);
    write_be16(total_be, 2);
    off += iap2_build_tlv(msg + off, sizeof(msg) - off, 2, total_be, 2);
    off += add_app_entry(msg + off, sizeof(msg) - off, 0, "com.stale.app", "Stale", 1, NULL, 0);
    assert(applinks_parse_update(&cat, msg, off, &done) && !done);

    /* Restart with same total=2 (state+total present), 1 bad bundle + 1 valid long Cyrillic name at sparse index 5 */
    char long_cyr[200];
    size_t clen = 0;
    while (clen + 2 < sizeof(long_cyr) - 1) {
        long_cyr[clen++] = (char)0xD0;
        long_cyr[clen++] = (char)0xAF; /* 'Я' */
    }
    long_cyr[clen] = '\0';

    off = iap2_build_tlv(msg, sizeof(msg), 0, &state, 1);
    write_be16(total_be, 2);
    off += iap2_build_tlv(msg + off, sizeof(msg) - off, 2, total_be, 2);
    off += add_app_entry(msg + off, sizeof(msg) - off, 1, "..bad", "Bad", 1, NULL, 0);
    off += add_app_entry(msg + off, sizeof(msg) - off, 5, "com.sparse.app", long_cyr, 2, NULL, 0);
    assert(applinks_parse_update(&cat, msg, off, &done) && done);
    assert(!cat.apps[0].present); /* stale entry cleared on restart */
    assert(cat.apps[5].present && strcmp(cat.apps[5].bundle, "com.sparse.app") == 0);
    assert(is_valid_utf8(cat.apps[5].name));

    /* Repeated state+total on chunk 2 of multi-packet 0xAD01 must NOT wipe chunk 1. */
    memset(&cat, 0, sizeof(cat));
    off = iap2_build_tlv(msg, sizeof(msg), 0, &state, 1);
    write_be16(total_be, 2);
    off += iap2_build_tlv(msg + off, sizeof(msg) - off, 2, total_be, 2);
    off += add_app_entry(msg + off, sizeof(msg) - off, 0, "com.chunk.one", "One", 1, NULL, 0);
    assert(applinks_parse_update(&cat, msg, off, &done) && !done);

    off = iap2_build_tlv(msg, sizeof(msg), 0, &state, 1);
    write_be16(total_be, 2);
    off += iap2_build_tlv(msg + off, sizeof(msg) - off, 2, total_be, 2);
    off += add_app_entry(msg + off, sizeof(msg) - off, 1, "com.chunk.two", "Two", 2, NULL, 0);
    assert(applinks_parse_update(&cat, msg, off, &done) && done);
    assert(cat.total == 2 && cat.received == 2);
    assert(cat.apps[0].present && strcmp(cat.apps[0].bundle, "com.chunk.one") == 0);
    assert(cat.apps[1].present && strcmp(cat.apps[1].bundle, "com.chunk.two") == 0);
}

static void test_end_to_end_caching(void) {
    char tmpdir[] = "/tmp/applinks_tmp_XXXXXX";
    char persistdir[] = "/tmp/applinks_persist_XXXXXX";
    assert(mkdtemp(tmpdir) != NULL);
    assert(mkdtemp(persistdir) != NULL);
    applinks_set_cache_dir(tmpdir);
    applinks_set_persist_dir(persistdir);

    /* Seed a saved-preset icon in persistdir: C-hook must reuse it and NEVER purge it. */
    char p_icons_dir[320], p_pinned_png[360], p_pinned_hash[360];
    snprintf(p_icons_dir, sizeof(p_icons_dir), "%s/icons", persistdir);
    assert(mkdir(p_icons_dir, 0755) == 0);
    snprintf(p_pinned_png, sizeof(p_pinned_png), "%s/com.pinned.app.png", p_icons_dir);
    snprintf(p_pinned_hash, sizeof(p_pinned_hash), "%s/com.pinned.app.hash", p_icons_dir);
    {
        uint8_t png0[10] = { 137, 80, 78, 71, 13, 10, 26, 10, 9, 9 };
        FILE* f = fopen(p_pinned_png, "wb"); assert(f); fwrite(png0, 1, sizeof(png0), f); fclose(f);
        FILE* hf = fopen(p_pinned_hash, "w"); assert(hf); fprintf(hf, "01020304\n"); fclose(hf);
    }

    applinks_module_def.on_init();
    assert(g_typed_cb != NULL);

    uint8_t ident[256];
    size_t idlen = build_identify(ident, sizeof(ident));
    hook_context_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.direction = MSG_DIR_OUTGOING;
    applinks_module_def.on_identify(&ctx, ident, idlen, sizeof(ident));
    ctx.identify_accepted = true;
    ctx.auth_done = true;
    applinks_module_def.on_state(&ctx, HOOK_EVENT_AUTH_DONE, NULL);
    assert(g_injected_count >= 1 && g_injected_msgs[0] == IAP2_MSG_APPLINKS_START);
    assert(applinks_get_state() == -1);

    /* Deliver 2-app AppLinksUpdate: Waze (missing -> fetch to /tmp) + Pinned (reused from persistdir). */
    uint8_t upd[512];
    uint8_t st = 2, cnt[2] = { 0, 2 };
    const uint8_t hash[4] = { 0xDE, 0xAD, 0xBE, 0xEF };
    const uint8_t phash[4] = { 0x01, 0x02, 0x03, 0x04 };
    size_t uoff = iap2_build_tlv(upd, sizeof(upd), 0, &st, 1);
    uoff += iap2_build_tlv(upd + uoff, sizeof(upd) - uoff, 2, cnt, 2);
    uoff += add_app_entry(upd + uoff, sizeof(upd) - uoff, 1, "com.waze.iphone", "Waze", 1, hash, 4);
    uoff += add_app_entry(upd + uoff, sizeof(upd) - uoff, 2, "com.pinned.app", "Pinned", 2, phash, 4);

    ctx.direction = MSG_DIR_INCOMING;
    iap2_frame_t f = { .msgid = IAP2_MSG_APPLINKS_UPDATE, .payload = upd, .payload_len = uoff };
    applinks_module_def.on_message(&ctx, &f);
    assert(applinks_get_state() == 2);
    assert(wait_for_int_at_least(&g_catalog_frame_count, 1));
    assert(strstr(g_last_catalog, "com.waze.iphone||Waze") != NULL);
    assert(strstr(g_last_catalog, p_pinned_png) != NULL);

    /* Wait briefly for worker to queue 0xAD03 RequestAppLinksIcons */
    assert(wait_for_int_at_least(&g_injected_count, 2));
    assert(g_injected_msgs[1] == IAP2_MSG_APPLINKS_REQUEST_ICONS);

    /* H2.12: stale 0xAD04 with ft_id=7 for another app, overwritten by fresh 0xAD04 ft_id=7 for Waze */
    uint8_t rsp[128];
    uint8_t ok = 1, ft = 7;
    size_t roff = iap2_build_tlv_str(rsp, sizeof(rsp), 0, "com.other.stale");
    roff += iap2_build_tlv(rsp + roff, sizeof(rsp) - roff, 1, &ok, 1);
    roff += iap2_build_tlv(rsp + roff, sizeof(rsp) - roff, 2, &ft, 1);
    iap2_frame_t frsp_stale = { .msgid = IAP2_MSG_APPLINKS_APP_ICON, .payload = rsp, .payload_len = roff };
    applinks_module_def.on_message(&ctx, &frsp_stale);

    roff = iap2_build_tlv_str(rsp, sizeof(rsp), 0, "com.waze.iphone");
    roff += iap2_build_tlv(rsp + roff, sizeof(rsp) - roff, 1, &ok, 1);
    roff += iap2_build_tlv(rsp + roff, sizeof(rsp) - roff, 2, &ft, 1);
    iap2_frame_t frsp = { .msgid = IAP2_MSG_APPLINKS_APP_ICON, .payload = rsp, .payload_len = roff };
    applinks_module_def.on_message(&ctx, &frsp);

    /* Deliver PNG icon -> async worker writes file and publishes EVT_APPLINKS_ICON */
    uint8_t png[12] = { 137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 1 };
    g_typed_cb(7, COVERART_FILE_APPLINK_ICON, NULL, 0, png, sizeof(png), g_typed_ctx);
    assert(wait_for_int_at_least(&g_icon_evt_count, 1));

    char p_png[320], p_jpg[320], p_hash[320], p_other[320], cmd[400];
    snprintf(p_png, sizeof(p_png), "%s/%scom.waze.iphone.png", tmpdir, APPLINKS_TMP_PREFIX);
    snprintf(p_jpg, sizeof(p_jpg), "%s/%scom.waze.iphone.jpg", tmpdir, APPLINKS_TMP_PREFIX);
    snprintf(p_hash, sizeof(p_hash), "%s/%scom.waze.iphone.hash", tmpdir, APPLINKS_TMP_PREFIX);
    /* Unrelated file in /tmp must NEVER be deleted by purge_tmp_icons. */
    snprintf(p_other, sizeof(p_other), "%s/carplay_hook.log", tmpdir);
    { FILE* lf = fopen(p_other, "w"); assert(lf); fprintf(lf, "keep\n"); fclose(lf); }
    struct stat sb;
    assert(stat(p_png, &sb) == 0 && sb.st_size == sizeof(png));
    assert(stat(p_hash, &sb) == 0 && sb.st_size > 0);
    assert(strstr(g_last_icon_evt, "com.waze.iphone") != NULL);

    /* H2.11: saving a newer JPG for same bundle must unlink stale PNG so PNG doesn't shadow JPG. */
    uint8_t meta_waze[64];
    const char* wb = "com.waze.iphone";
    size_t wblen = strlen(wb) + 1;
    write_be16(meta_waze, (uint16_t)wblen);
    memcpy(meta_waze + 2, wb, wblen);
    uint8_t jpg[8] = { 0xFF, 0xD8, 0xFF, 0xE0, 0, 1, 2, 3 };
    g_typed_cb(8, COVERART_FILE_APPLINK_ICON, meta_waze, 2 + wblen, jpg, sizeof(jpg), g_typed_ctx);
    assert(wait_for_int_at_least(&g_icon_evt_count, 2));
    assert(stat(p_jpg, &sb) == 0 && sb.st_size == sizeof(jpg));
    assert(stat(p_png, &sb) != 0);

    /* C2.6: huge 256-app catalog with long names/bundles splits across multiple <64 KiB bus frames. */
    int cat_before = g_catalog_frame_count;
    uint8_t* big_chunk = (uint8_t*)malloc(32768);
    assert(big_chunk != NULL);
    uint8_t big_cnt[2] = { 1, 0 }; /* 256 */
    for (uint16_t base = 0; base < 256; base += 64) {
        size_t boff = 0;
        if (base == 0) {
            boff += iap2_build_tlv(big_chunk + boff, 32768 - boff, 0, &st, 1);
            boff += iap2_build_tlv(big_chunk + boff, 32768 - boff, 2, big_cnt, 2);
        }
        for (uint16_t i = base; i < base + 64; i++) {
            char bn[120], nm[120];
            uint8_t h32[32];
            memset(h32, (int)(i & 0xFF), sizeof(h32));
            snprintf(bn, sizeof(bn), "com.longcompanyname.carplay.application.identifier.slot%03u", i);
            snprintf(nm, sizeof(nm), "Very Long CarPlay Application Display Name With Pipes | And Slash \\ Slot %03u", i);
            boff += add_app_entry(big_chunk + boff, 32768 - boff, i, bn, nm, 2, h32, sizeof(h32));
        }
        iap2_frame_t fb = { .msgid = IAP2_MSG_APPLINKS_UPDATE, .payload = big_chunk, .payload_len = boff };
        applinks_module_def.on_message(&ctx, &fb);
    }
    free(big_chunk);
    assert(wait_for_int_at_least(&g_catalog_frame_count, cat_before + 2));
    assert(g_max_catalog_frame_len < 65536u);

    /* Refresh command (payload {1}) after initial StartAppLinks must inject
     * StopAppLinks (0xAD02) before StartAppLinks (0xAD00) so iOS accessoryd
     * clears started state and re-emits 0xAD01. */
    assert(g_cmd_cb != NULL);
    pthread_mutex_lock(&g_stub_lock);
    int inj_before_refresh = g_injected_count;
    pthread_mutex_unlock(&g_stub_lock);
    uint8_t refresh_cmd = 1;
    g_cmd_cb(CMD_APPLINKS_REFRESH, 0, &refresh_cmd, 1, NULL);
    pthread_mutex_lock(&g_stub_lock);
    assert(g_injected_count >= inj_before_refresh + 2);
    assert(g_injected_msgs[inj_before_refresh] == IAP2_MSG_APPLINKS_STOP);
    assert(g_injected_lens[inj_before_refresh] == 0);
    assert(g_injected_msgs[inj_before_refresh + 1] == IAP2_MSG_APPLINKS_START);
    assert(g_injected_lens[inj_before_refresh + 1] > 0);
    int inj_before_resync = g_injected_count;
    pthread_mutex_unlock(&g_stub_lock);

    /* HOOK_EVENT_RESYNC after already started must also stop then start. */
    applinks_module_def.on_state(&ctx, HOOK_EVENT_RESYNC, NULL);
    pthread_mutex_lock(&g_stub_lock);
    assert(g_injected_count >= inj_before_resync + 2);
    assert(g_injected_msgs[inj_before_resync] == IAP2_MSG_APPLINKS_STOP);
    assert(g_injected_msgs[inj_before_resync + 1] == IAP2_MSG_APPLINKS_START);
    pthread_mutex_unlock(&g_stub_lock);

    /* H2.13 + transient /tmp policy: disconnect clears sticky catalog AND purges /tmp icons
     * while leaving persistent saved-preset icons untouched. */
    /* Explicit state=0 update reports 0 (distinct from -1 unknown), then disconnect resets to -1. */
    {
        uint8_t st0 = 0;
        uint8_t upd0[16];
        size_t u0len = iap2_build_tlv(upd0, sizeof(upd0), 0, &st0, 1);
        iap2_frame_t f0 = { .msgid = IAP2_MSG_APPLINKS_UPDATE, .payload = upd0, .payload_len = u0len };
        ctx.direction = MSG_DIR_INCOMING;
        applinks_module_def.on_message(&ctx, &f0);
        assert(applinks_get_state() == 0);
    }

    int cat_before_disc = g_catalog_frame_count;
    applinks_module_def.on_state(&ctx, HOOK_EVENT_DISCONNECT, NULL);
    assert(applinks_get_state() == -1);
    assert(wait_for_int_at_least(&g_catalog_frame_count, cat_before_disc + 1));
    assert(strstr(g_last_catalog, "state=0") != NULL);

    /* Wait briefly for worker to finish purging flat carplay_icon_* files in tmpdir. */
    struct timespec pt = { 0, 5000000L };
    for (int t = 0; t < 200 && stat(p_jpg, &sb) == 0; t++) nanosleep(&pt, NULL);
    assert(stat(p_jpg, &sb) != 0);
    assert(stat(p_hash, &sb) != 0);
    assert(stat(p_other, &sb) == 0);      /* unrelated /tmp file untouched */
    assert(stat(p_pinned_png, &sb) == 0); /* persistent preset icon survives disconnect */

    /* Empty 0xAD01 (neither state nor entries) must not mark state_known or mutate state. */
    {
        applinks_catalog_t tmp;
        bool done = false;
        memset(&tmp, 0, sizeof(tmp));
        assert(!applinks_parse_update(&tmp, NULL, 0, &done));
        assert(!tmp.state_known && tmp.state == 0);

        /* Entry-only 0xAD01 (no state TLV, with entry) must mark state_known=true and state=2. */
        uint8_t eo[256];
        uint8_t cnt1[2] = { 0, 1 };
        const uint8_t h1[4] = { 1, 2, 3, 4 };
        size_t eolen = iap2_build_tlv(eo, sizeof(eo), 2, cnt1, 2);
        eolen += add_app_entry(eo + eolen, sizeof(eo) - eolen, 1, "com.test.only", "Only", 1, h1, 4);
        assert(applinks_parse_update(&tmp, eo, eolen, &done));
        assert(done && tmp.state_known && tmp.state == 2);
    }

    applinks_module_def.on_shutdown();
    snprintf(cmd, sizeof(cmd), "rm -rf %s %s", tmpdir, persistdir);
    assert(system(cmd) == 0);
}

int main(void) {
    test_coverart_stream_demux();
    test_protocol_helpers();
    test_end_to_end_caching();
    printf("OK\n");
    return 0;
}
