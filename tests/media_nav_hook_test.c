/* media_nav_hook: PlaybackAppBundleID extraction from iAP2 0x5001 Group 1 Attr 0x0010,
 * table integrity + case-insensitive URL resolution + nowplaying: fallback, session reset
 * on disconnect / full teardown (preserving state across selective teardown), and
 * AirPlayReceiverSessionRequestUI sentinel ("media:") rewrite without CF leaks. */
#include "media/media_nav_hook.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int media_nav_test_dispatch(
    int (*real_fn)(void *, const void *, void *, void *),
    void *(*cf_str)(void *, const char *, unsigned int),
    uint8_t (*cf_equal)(const void *, const void *),
    void (*cf_release)(const void *),
    void *session, const void *inURL, void *inCompletion, void *inContext);
int media_nav_test_dispatch_ex(
    int (*real_fn)(void *, const void *, void *, void *),
    void *(*cf_str)(void *, const char *, unsigned int),
    uint8_t (*cf_equal)(const void *, const void *),
    uint8_t (*cf_get_cstr)(const void *, char *, int, uint32_t),
    void (*cf_release)(const void *),
    int applinks_state,
    void *session, const void *inURL, void *inCompletion, void *inContext);
size_t media_nav_test_table_count(void);
const char *media_nav_test_table_bundle(size_t i);
const char *media_nav_test_table_url(size_t i);
size_t media_nav_test_app_fallback_count(void);
const char *media_nav_test_app_fallback_bundle(size_t i);
const char *media_nav_test_app_fallback_url(size_t i);

/* ---- fake CoreFoundation strings for dispatch testing ---- */
typedef struct {
    char text[128];
    int refs;
} fake_cfstr_t;

static int g_cf_allocs;
static int g_cf_releases;

static void *fake_cf_str(void *alloc, const char *s, unsigned int enc) {
    fake_cfstr_t *o;
    (void)alloc;
    assert(enc == 0x08000100u);
    assert(s != NULL);
    o = (fake_cfstr_t *)calloc(1, sizeof(*o));
    assert(o != NULL);
    safe_strcpy(o->text, s, sizeof(o->text));
    o->refs = 1;
    g_cf_allocs++;
    return o;
}

static uint8_t fake_cf_equal(const void *a, const void *b) {
    const fake_cfstr_t *sa = (const fake_cfstr_t *)a;
    const fake_cfstr_t *sb = (const fake_cfstr_t *)b;
    if (!sa || !sb) return 0;
    return strcmp(sa->text, sb->text) == 0;
}

static uint8_t fake_cf_get_cstr(const void *obj, char *buf, int cap, uint32_t enc) {
    const fake_cfstr_t *s = (const fake_cfstr_t *)obj;
    size_t len;
    assert(enc == 0x08000100u);
    if (!s || !buf || cap <= 0) return 0;
    len = strlen(s->text);
    if (len + 1 > (size_t)cap) return 0;
    memcpy(buf, s->text, len + 1);
    return 1;
}

static void fake_cf_release(const void *obj) {
    fake_cfstr_t *o = (fake_cfstr_t *)obj;
    assert(o != NULL && o->refs == 1);
    o->refs = 0;
    g_cf_releases++;
    free(o);
}

static char g_last_url[128];
static int g_last_was_null;
static void *g_last_session;
static void *g_last_completion;
static void *g_last_context;
static int g_real_calls;

static int fake_real_request_ui(void *session, const void *inURL,
                                void *inCompletion, void *inContext) {
    g_real_calls++;
    g_last_session = session;
    g_last_completion = inCompletion;
    g_last_context = inContext;
    if (!inURL) {
        g_last_was_null = 1;
        g_last_url[0] = '\0';
    } else {
        g_last_was_null = 0;
        safe_strcpy(g_last_url, ((const fake_cfstr_t *)inURL)->text, sizeof(g_last_url));
    }
    return 42;
}

/* Build a 0x5001 payload containing Group 0 (title) + Group 1 (status + app_name + optional bundle_id). */
static size_t build_np_payload(uint8_t *out, size_t max, const char *title,
                               const char *app_name, const char *bundle_id,
                               int include_bundle_tlv) {
    uint8_t g0[128], g1[256];
    size_t g0n = 0, g1n = 0, off = 0, w;
    uint8_t playing = 1;

    if (title) {
        w = iap2_build_tlv_str(g0 + g0n, sizeof(g0) - g0n, 1, title);
        assert(w > 0);
        g0n += w;
        w = iap2_build_tlv(out + off, max - off, 0, g0, g0n);
        assert(w > 0);
        off += w;
    }

    w = iap2_build_tlv_u8(g1 + g1n, sizeof(g1) - g1n, 0, playing);
    assert(w > 0);
    g1n += w;
    if (app_name) {
        w = iap2_build_tlv_str(g1 + g1n, sizeof(g1) - g1n, 7, app_name);
        assert(w > 0);
        g1n += w;
    }
    if (include_bundle_tlv) {
        const char *s = bundle_id ? bundle_id : "";
        w = iap2_build_tlv_str(g1 + g1n, sizeof(g1) - g1n, 0x0010, s);
        assert(w > 0);
        g1n += w;
    }
    w = iap2_build_tlv(out + off, max - off, 1, g1, g1n);
    assert(w > 0);
    off += w;
    return off;
}

static void deliver_0x5001(msg_direction_t dir, const uint8_t *payload, size_t len) {
    hook_context_t ctx;
    iap2_frame_t frame;
    memset(&ctx, 0, sizeof(ctx));
    memset(&frame, 0, sizeof(frame));
    ctx.direction = dir;
    frame.msgid = IAP2_MSG_NOW_PLAYING_UPDATE;
    frame.payload = payload;
    frame.payload_len = len;
    assert(media_nav_module_def.on_message(&ctx, &frame) == false);
}

static int ci_eq(const char *a, const char *b) {
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb + ('a' - 'A'));
        if (ca != cb) return 0;
    }
    return *a == '\0' && *b == '\0';
}

int main(void) {
    size_t i, j, count;
    uint8_t payload[512];
    size_t plen;
    char out[MEDIA_NAV_BUNDLE_MAX];
    fake_cfstr_t in_media = { "media:", 1 };
    fake_cfstr_t in_nowplaying = { "nowplaying:", 1 };
    fake_cfstr_t in_maps = { "maps:", 1 };
    fake_cfstr_t in_phone = { "mobilephone:", 1 };
    int dummy_session = 1, dummy_comp = 2, dummy_ctx = 3, dummy_req = 4;

    /* 1. Table integrity: non-empty, valid URLs, no case-insensitive duplicate bundle IDs. */
    count = media_nav_test_table_count();
    assert(count >= 80);
    for (i = 0; i < count; i++) {
        const char *b = media_nav_test_table_bundle(i);
        const char *u = media_nav_test_table_url(i);
        assert(b && b[0]);
        assert(u && u[0] && strchr(u, ':') != NULL);
        assert(strcmp(media_nav_resolve_url(b), u) == 0);
        for (j = i + 1; j < count; j++) {
            assert(!ci_eq(b, media_nav_test_table_bundle(j)));
        }
    }

    /* 2. Spot-check verified mappings + case-insensitivity + fallback. */
    assert(strcmp(media_nav_resolve_url("com.apple.Music"), "music:") == 0);
    assert(strcmp(media_nav_resolve_url("com.apple.podcasts"), "podcasts:") == 0);
    assert(strcmp(media_nav_resolve_url("com.apple.iBooks"), "ibooks:") == 0);
    assert(strcmp(media_nav_resolve_url("com.aspiro.TIDAL"), "tidal:") == 0);
    assert(strcmp(media_nav_resolve_url("com.aspiro.tidal"), "tidal:") == 0);
    assert(strcmp(media_nav_resolve_url("COM.SPOTIFY.CLIENT"), "spotify:") == 0);
    assert(strcmp(media_nav_resolve_url("com.google.ios.youtubemusic"), "youtubemusic:") == 0);
    assert(strcmp(media_nav_resolve_url("com.qobuz.music"), "https://open.qobuz.com/") == 0);
    assert(strcmp(media_nav_resolve_url("ru.yandex.mobile.music"), "yandexmusic:") == 0);
    assert(strcmp(media_nav_resolve_url("ru.plus.bookmate"), "https://books.yandex.ru/") == 0);
    assert(strcmp(media_nav_resolve_url("com.music.vk"), "vkmusic:") == 0);
    assert(strcmp(media_nav_resolve_url("com.zvooq.app"), "https://open.zvuk.com/") == 0);
    assert(strcmp(media_nav_resolve_url("audio.silazvuka"), "https://open.zvuk.com/") == 0);
    assert(strcmp(media_nav_resolve_url("com.sound.power"), "https://open.zvuk.com/") == 0);
    assert(strcmp(media_nav_resolve_url("me.soundapp.zvyk"), "https://open.zvuk.com/") == 0);
    assert(strcmp(media_nav_resolve_url("me.unisound.openplay"), "https://open.zvuk.com/") == 0);
    assert(strcmp(media_nav_resolve_url("ru.mts.mobile.music"), "https://music.mts.ru/") == 0);
    assert(strcmp(media_nav_resolve_url("ru.litres.app"), "https://www.litres.ru/") == 0);
    assert(strcmp(media_nav_resolve_url("com.audible.iphone"), "audible:") == 0);
    assert(strcmp(media_nav_resolve_url("fm.overcast.overcast"), "overcast:") == 0);
    assert(strcmp(media_nav_resolve_url("au.com.shiftyjelly.podcasts"), "pktc:") == 0);
    assert(strcmp(media_nav_resolve_url("com.storytel.iphone"), "https://www.storytel.com/") == 0);
    assert(strcmp(media_nav_resolve_url("tv.plex.labs.plexamp"), "plexamp:") == 0);
    assert(strcmp(media_nav_resolve_url("com.roon.onthego"), "roonarc:") == 0);
    assert(strcmp(media_nav_resolve_url("com.foobar2000.mobile"), "foobar2000:") == 0);
    assert(strcmp(media_nav_resolve_url("org.videolan.vlc-ios"), "vlc:") == 0);
    assert(strcmp(media_nav_resolve_url("com.leshko.flap"), "lsflap:") == 0);
    assert(strcmp(media_nav_resolve_url("com.leshko.cloudplayer"), "lsevermusic:") == 0);
    assert(strcmp(media_nav_resolve_url("com.tunein.TuneInRadio"), "tunein:") == 0);
    assert(strcmp(media_nav_resolve_url("com.tencent.QQMusic"), "qqmusic:") == 0);
    assert(strcmp(media_nav_resolve_url("com.netease.cloudmusic"), "orpheus:") == 0);
    assert(strcmp(media_nav_resolve_url(NULL), "nowplaying:") == 0);
    assert(strcmp(media_nav_resolve_url(""), "nowplaying:") == 0);
    assert(strcmp(media_nav_resolve_url("com.unknown.player"), "nowplaying:") == 0);

    /* 3. iAP2 0x5001 TLV extraction (Group 1 Attr 0x0010). */
    plen = build_np_payload(payload, sizeof(payload), "Track", "TIDAL", "com.aspiro.TIDAL", 1);
    assert(media_nav_extract_bundle_id(payload, plen, out, sizeof(out)) == 1);
    assert(strcmp(out, "com.aspiro.TIDAL") == 0);

    /* Empty string in Attr 0x0010 (paused/idle) returns 0. */
    plen = build_np_payload(payload, sizeof(payload), NULL, NULL, "", 1);
    assert(media_nav_extract_bundle_id(payload, plen, out, sizeof(out)) == 0);

    /* Group 1 without Attr 0x0010 (elapsed-only update) returns 0. */
    plen = build_np_payload(payload, sizeof(payload), NULL, "TIDAL", NULL, 0);
    assert(media_nav_extract_bundle_id(payload, plen, out, sizeof(out)) == 0);

    /* Truncated / malformed payload returns 0 safely. */
    {
        static const uint8_t bad1[] = { 0x00, 0x03, 0x00, 0x01 };
        static const uint8_t bad2[] = { 0x00, 0x20, 0x00, 0x01, 0x00, 0x08 };
        assert(media_nav_extract_bundle_id(NULL, 10, out, sizeof(out)) == 0);
        assert(media_nav_extract_bundle_id(bad1, sizeof(bad1), out, sizeof(out)) == 0);
        assert(media_nav_extract_bundle_id(bad2, sizeof(bad2), out, sizeof(out)) == 0);
    }

    /* 4. Module lifecycle + dispatch rewriting. */
    media_nav_clear_bundle_id();

    /* Idle session: "media:" falls back to "nowplaying:". */
    assert(media_nav_test_dispatch(fake_real_request_ui, fake_cf_str, fake_cf_equal, fake_cf_release,
                                   &dummy_session, &in_media, &dummy_comp, &dummy_ctx) == 42);
    assert(!g_last_was_null && strcmp(g_last_url, "nowplaying:") == 0);
    assert(g_last_session == &dummy_session && g_last_completion == &dummy_comp && g_last_context == &dummy_ctx);
    assert(g_cf_allocs == g_cf_releases);

    /* Incoming 0x5001 with TIDAL updates active bundle; outgoing is ignored. */
    plen = build_np_payload(payload, sizeof(payload), "Song", "TIDAL", "com.aspiro.TIDAL", 1);
    deliver_0x5001(MSG_DIR_OUTGOING, payload, plen);
    media_nav_get_bundle_id(out, sizeof(out));
    assert(out[0] == '\0');

    deliver_0x5001(MSG_DIR_INCOMING, payload, plen);
    media_nav_get_bundle_id(out, sizeof(out));
    assert(strcmp(out, "com.aspiro.TIDAL") == 0);

    /* Subsequent empty Attr 0x0010 (pause/stop) must NOT clobber TIDAL. */
    plen = build_np_payload(payload, sizeof(payload), NULL, NULL, "", 1);
    deliver_0x5001(MSG_DIR_INCOMING, payload, plen);
    media_nav_get_bundle_id(out, sizeof(out));
    assert(strcmp(out, "com.aspiro.TIDAL") == 0);

    /* MEDIA sentinel rewrites to "tidal:". */
    assert(media_nav_test_dispatch(fake_real_request_ui, fake_cf_str, fake_cf_equal, fake_cf_release,
                                   &dummy_session, &in_media, &dummy_comp, &dummy_ctx) == 42);
    assert(strcmp(g_last_url, "tidal:") == 0);
    assert(g_cf_allocs == g_cf_releases);

    /* RADIO ("nowplaying:"), NAV ("maps:"), TEL ("mobilephone:"), and NULL pass through untouched. */
    assert(media_nav_test_dispatch(fake_real_request_ui, fake_cf_str, fake_cf_equal, fake_cf_release,
                                   &dummy_session, &in_nowplaying, NULL, NULL) == 42);
    assert(strcmp(g_last_url, "nowplaying:") == 0);
    assert(media_nav_test_dispatch(fake_real_request_ui, fake_cf_str, fake_cf_equal, fake_cf_release,
                                   &dummy_session, &in_maps, NULL, NULL) == 42);
    assert(strcmp(g_last_url, "maps:") == 0);
    assert(media_nav_test_dispatch(fake_real_request_ui, fake_cf_str, fake_cf_equal, fake_cf_release,
                                   &dummy_session, &in_phone, NULL, NULL) == 42);
    assert(strcmp(g_last_url, "mobilephone:") == 0);
    assert(media_nav_test_dispatch(fake_real_request_ui, fake_cf_str, fake_cf_equal, fake_cf_release,
                                   &dummy_session, NULL, NULL, NULL) == 42);
    assert(g_last_was_null == 1);
    assert(g_cf_allocs == g_cf_releases);

    /* Switching player to Qobuz rewrites MEDIA to Universal Link. */
    plen = build_np_payload(payload, sizeof(payload), "Flac", "Qobuz", "com.qobuz.music", 1);
    deliver_0x5001(MSG_DIR_INCOMING, payload, plen);
    assert(media_nav_test_dispatch(fake_real_request_ui, fake_cf_str, fake_cf_equal, fake_cf_release,
                                   &dummy_session, &in_media, NULL, NULL) == 42);
    assert(strcmp(g_last_url, "https://open.qobuz.com/") == 0);

    /* Unknown player falls back to "nowplaying:". */
    plen = build_np_payload(payload, sizeof(payload), "Track", "Indie", "com.example.unlisted", 1);
    deliver_0x5001(MSG_DIR_INCOMING, payload, plen);
    assert(media_nav_test_dispatch(fake_real_request_ui, fake_cf_str, fake_cf_equal, fake_cf_release,
                                   &dummy_session, &in_media, NULL, NULL) == 42);
    assert(strcmp(g_last_url, "nowplaying:") == 0);

    /* Selective teardown (request != NULL) keeps bundle; full teardown (request == NULL) clears it. */
    media_nav_set_bundle_id("com.spotify.client");
    media_nav_module_def.airplay.on_teardown(&dummy_session, &dummy_req, 0);
    media_nav_get_bundle_id(out, sizeof(out));
    assert(strcmp(out, "com.spotify.client") == 0);

    media_nav_module_def.airplay.on_teardown(&dummy_session, NULL, 0);
    media_nav_get_bundle_id(out, sizeof(out));
    assert(out[0] == '\0');

    /* Disconnect / new Identify clears bundle. */
    media_nav_set_bundle_id("com.apple.Music");
    media_nav_module_def.on_state(NULL, HOOK_EVENT_IDENTIFY_START, NULL);
    media_nav_get_bundle_id(out, sizeof(out));
    assert(out[0] == '\0');

    media_nav_set_bundle_id("com.apple.podcasts");
    media_nav_module_def.on_state(NULL, HOOK_EVENT_DISCONNECT, NULL);
    media_nav_get_bundle_id(out, sizeof(out));
    assert(out[0] == '\0');

    /* 5. Enhanced Integration fallback table integrity + resolution + dispatch. */
    {
        size_t fb_count = media_nav_test_app_fallback_count();
        assert(fb_count >= 4);
        for (i = 0; i < fb_count; i++) {
            const char *b = media_nav_test_app_fallback_bundle(i);
            const char *u = media_nav_test_app_fallback_url(i);
            assert(b && b[0]);
            assert(u && u[0] && strchr(u, ':') != NULL);
            assert(strcmp(media_nav_resolve_app_fallback_url(b, 1), u) == 0);
            for (j = i + 1; j < fb_count; j++) {
                assert(!ci_eq(b, media_nav_test_app_fallback_bundle(j)));
            }
            for (j = 0; j < count; j++) {
                assert(!ci_eq(b, media_nav_test_table_bundle(j)));
            }
        }
    }

    assert(strcmp(media_nav_resolve_app_fallback_url("com.apple.Maps", 1), "maps:") == 0);
    assert(media_nav_resolve_app_fallback_url("com.apple.Maps", 0) == NULL);
    assert(strcmp(media_nav_resolve_app_fallback_url("com.apple.mobilephone", 0), "mobilephone:") == 0);
    assert(strcmp(media_nav_resolve_app_fallback_url("com.apple.MobileSMS", 0), "messages:") == 0);
    assert(strcmp(media_nav_resolve_app_fallback_url("COM.APPLE.MOBILESMS", 0), "messages:") == 0);
    assert(strcmp(media_nav_resolve_app_fallback_url("com.waze.iphone", 0), "waze:") == 0);
    assert(strcmp(media_nav_resolve_app_fallback_url("com.spotify.client", 0), "spotify:") == 0);
    assert(strcmp(media_nav_resolve_app_fallback_url("com.qobuz.music", 0), "https://open.qobuz.com/") == 0);
    assert(media_nav_resolve_app_fallback_url(NULL, 1) == NULL);
    assert(media_nav_resolve_app_fallback_url("", 1) == NULL);
    assert(media_nav_resolve_app_fallback_url("net.whatsapp.WhatsApp", 1) == NULL);

    {
        fake_cfstr_t app_sms = { "app:com.apple.MobileSMS", 1 };
        fake_cfstr_t app_sms_slashes = { "app://com.apple.MobileSMS", 1 };
        fake_cfstr_t app_sms_upper = { "APP://COM.APPLE.MOBILESMS", 1 };
        fake_cfstr_t app_maps = { "app:com.apple.Maps", 1 };
        fake_cfstr_t app_phone = { "app:com.apple.mobilephone", 1 };
        fake_cfstr_t app_waze = { "app:com.waze.iphone", 1 };
        fake_cfstr_t app_spotify = { "app:com.spotify.client", 1 };
        fake_cfstr_t app_qobuz = { "app:com.qobuz.music", 1 };
        fake_cfstr_t app_whatsapp = { "app:net.whatsapp.WhatsApp", 1 };
        fake_cfstr_t app_empty = { "app:", 1 };
        fake_cfstr_t app_empty_slashes = { "app://", 1 };

        /* EI=2 (available): pass through native app:<bundle> unchanged. */
        assert(media_nav_test_dispatch_ex(fake_real_request_ui, fake_cf_str, fake_cf_equal,
                                          fake_cf_get_cstr, fake_cf_release, 2,
                                          &dummy_session, &app_sms, NULL, NULL) == 42);
        assert(strcmp(g_last_url, "app:com.apple.MobileSMS") == 0);
        assert(media_nav_test_dispatch_ex(fake_real_request_ui, fake_cf_str, fake_cf_equal,
                                          fake_cf_get_cstr, fake_cf_release, 2,
                                          &dummy_session, &app_spotify, NULL, NULL) == 42);
        assert(strcmp(g_last_url, "app:com.spotify.client") == 0);

        /* EI=-1 (unknown / pre-0xAD01): exact-app schemes fall back, category-ambiguous
         * com.apple.Maps passes through so startup race cannot divert Apple Maps to Waze. */
        assert(media_nav_test_dispatch_ex(fake_real_request_ui, fake_cf_str, fake_cf_equal,
                                          fake_cf_get_cstr, fake_cf_release, -1,
                                          &dummy_session, &app_maps, NULL, NULL) == 42);
        assert(strcmp(g_last_url, "app:com.apple.Maps") == 0);
        assert(media_nav_test_dispatch_ex(fake_real_request_ui, fake_cf_str, fake_cf_equal,
                                          fake_cf_get_cstr, fake_cf_release, -1,
                                          &dummy_session, &app_sms, NULL, NULL) == 42);
        assert(strcmp(g_last_url, "messages:") == 0);
        assert(media_nav_test_dispatch_ex(fake_real_request_ui, fake_cf_str, fake_cf_equal,
                                          fake_cf_get_cstr, fake_cf_release, -1,
                                          &dummy_session, &app_spotify, NULL, NULL) == 42);
        assert(strcmp(g_last_url, "spotify:") == 0);

        /* EI=0 / EI=1: rewrite known bundles (including app:// and com.apple.Maps -> maps:). */
        assert(media_nav_test_dispatch_ex(fake_real_request_ui, fake_cf_str, fake_cf_equal,
                                          fake_cf_get_cstr, fake_cf_release, 0,
                                          &dummy_session, &app_sms, NULL, NULL) == 42);
        assert(strcmp(g_last_url, "messages:") == 0);
        assert(media_nav_test_dispatch_ex(fake_real_request_ui, fake_cf_str, fake_cf_equal,
                                          fake_cf_get_cstr, fake_cf_release, 0,
                                          &dummy_session, &app_sms_slashes, NULL, NULL) == 42);
        assert(strcmp(g_last_url, "messages:") == 0);
        assert(media_nav_test_dispatch_ex(fake_real_request_ui, fake_cf_str, fake_cf_equal,
                                          fake_cf_get_cstr, fake_cf_release, 0,
                                          &dummy_session, &app_sms_upper, NULL, NULL) == 42);
        assert(strcmp(g_last_url, "messages:") == 0);
        assert(media_nav_test_dispatch_ex(fake_real_request_ui, fake_cf_str, fake_cf_equal,
                                          fake_cf_get_cstr, fake_cf_release, 1,
                                          &dummy_session, &app_maps, NULL, NULL) == 42);
        assert(strcmp(g_last_url, "maps:") == 0);
        assert(media_nav_test_dispatch_ex(fake_real_request_ui, fake_cf_str, fake_cf_equal,
                                          fake_cf_get_cstr, fake_cf_release, 0,
                                          &dummy_session, &app_phone, NULL, NULL) == 42);
        assert(strcmp(g_last_url, "mobilephone:") == 0);
        assert(media_nav_test_dispatch_ex(fake_real_request_ui, fake_cf_str, fake_cf_equal,
                                          fake_cf_get_cstr, fake_cf_release, 0,
                                          &dummy_session, &app_waze, NULL, NULL) == 42);
        assert(strcmp(g_last_url, "waze:") == 0);
        assert(media_nav_test_dispatch_ex(fake_real_request_ui, fake_cf_str, fake_cf_equal,
                                          fake_cf_get_cstr, fake_cf_release, 0,
                                          &dummy_session, &app_spotify, NULL, NULL) == 42);
        assert(strcmp(g_last_url, "spotify:") == 0);
        assert(media_nav_test_dispatch_ex(fake_real_request_ui, fake_cf_str, fake_cf_equal,
                                          fake_cf_get_cstr, fake_cf_release, 1,
                                          &dummy_session, &app_qobuz, NULL, NULL) == 42);
        assert(strcmp(g_last_url, "https://open.qobuz.com/") == 0);

        /* EI=0 with unknown bundle or empty app:/app:// passes through untouched (never nowplaying:). */
        assert(media_nav_test_dispatch_ex(fake_real_request_ui, fake_cf_str, fake_cf_equal,
                                          fake_cf_get_cstr, fake_cf_release, 0,
                                          &dummy_session, &app_whatsapp, NULL, NULL) == 42);
        assert(strcmp(g_last_url, "app:net.whatsapp.WhatsApp") == 0);
        assert(media_nav_test_dispatch_ex(fake_real_request_ui, fake_cf_str, fake_cf_equal,
                                          fake_cf_get_cstr, fake_cf_release, 0,
                                          &dummy_session, &app_empty, NULL, NULL) == 42);
        assert(strcmp(g_last_url, "app:") == 0);
        assert(media_nav_test_dispatch_ex(fake_real_request_ui, fake_cf_str, fake_cf_equal,
                                          fake_cf_get_cstr, fake_cf_release, 0,
                                          &dummy_session, &app_empty_slashes, NULL, NULL) == 42);
        assert(strcmp(g_last_url, "app://") == 0);

        /* NULL cf_get_cstr degrades safely without crash or leak. */
        assert(media_nav_test_dispatch_ex(fake_real_request_ui, fake_cf_str, fake_cf_equal,
                                          NULL, fake_cf_release, 0,
                                          &dummy_session, &app_sms, NULL, NULL) == 42);
        assert(strcmp(g_last_url, "app:com.apple.MobileSMS") == 0);
    }

    /* Spoken-audio classification: dedicated podcast/audiobook apps only. */
    assert(media_nav_is_spoken_app("com.apple.podcasts") == 1);
    assert(media_nav_is_spoken_app("COM.APPLE.PODCASTS") == 1);
    assert(media_nav_is_spoken_app("com.apple.iBooks") == 1);
    assert(media_nav_is_spoken_app("com.audible.iphone") == 1);
    assert(media_nav_is_spoken_app("fm.overcast.overcast") == 1);
    assert(media_nav_is_spoken_app("ru.litres.app") == 1);
    assert(media_nav_is_spoken_app("ru.plus.bookmate") == 1);
    assert(media_nav_is_spoken_app("com.apple.Music") == 0);
    assert(media_nav_is_spoken_app("com.spotify.client") == 0);
    assert(media_nav_is_spoken_app("com.google.ios.youtubemusic") == 0);
    assert(media_nav_is_spoken_app("com.tunein.TuneInRadio") == 0);
    assert(media_nav_is_spoken_app("com.bbc.sounds") == 0);
    assert(media_nav_is_spoken_app("com.hoopladigital.hoopla") == 0);
    assert(media_nav_is_spoken_app("fm.castbox.audiobook.radio.podcast") == 0);
    assert(media_nav_is_spoken_app("com.unknown.app") == 0);
    assert(media_nav_is_spoken_app("") == 0);
    assert(media_nav_is_spoken_app(NULL) == 0);

    assert(g_cf_allocs == g_cf_releases);
    printf("media_nav_hook: %zu apps, 0x5001 extract, rewrite, app: fallback & lifecycle PASS\n", count);
    return 0;
}
