/*
 * Media Navigation Hook - see media_nav_hook.h.
 *
 * Wired and wireless CarPlay both deliver incoming iAP2 NowPlayingUpdate
 * (0x5001) frames to registered modules via hook_dispatch_message().
 * Group 1 (PlaybackAttributes), Attr 16 (0x0010) carries PlaybackAppBundleID
 * (NUL-terminated UTF-8).  We remember the latest non-empty bundle ID for the
 * active session and rewrite ConsoleKeyCarPlay's "media:" sentinel inside
 * AirPlayReceiverSessionRequestUI before stock libairplay sends it to iOS.
 *
 * CFLite ABI note: we use CFStringCreateWithCString (3 args), CFEqual
 * (2 args, Boolean/uint8_t return), CFStringGetCString (4 args, Boolean/uint8_t
 * return — proven in altscreen_hook, audio_hook, iap_channel, wireless/media),
 * and CFRelease (1 arg).
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */

#include "media_nav_hook.h"
#ifndef MEDIA_NAV_HOOK_TESTING
#include "../applinks/applinks_hook.h"
#endif

#include <pthread.h>
#include <string.h>

DEFINE_LOG_MODULE(MEDIA_NAV);

#define IAP2_NP_GROUP_PLAYBACK          1u
#define IAP2_NP_ATTR_APP_BUNDLE_ID      0x0010u
#define MEDIA_NAV_CFENC_UTF8            0x08000100u
#define MEDIA_NAV_UNSUPPORTED_ERR       (-6735)

typedef struct {
    const char *bundle_id;
    const char *url;
    uint8_t     is_spoken; /* 1 = dedicated podcast/audiobook app */
} media_nav_entry_t;

/* Verified CarPlay audio app PlaybackAppBundleID -> requestUI URL mappings
 * (custom URL schemes and AASA-verified Universal Links; iOS DashBoard opens
 * both via -[DBDashboard _handleSessionURL:] without Enhanced Integration). */
static const media_nav_entry_t k_media_nav_table[] = {
    /* Apple */
    { "com.apple.Music",                        "music:",                   0 },
    { "com.apple.music.classical",              "classical:",               0 },
    { "com.apple.podcasts",                     "podcasts:",                1 },
    { "com.apple.iBooks",                       "ibooks:",                  1 },

    /* Global Streaming */
    { "com.spotify.client",                     "spotify:",                 0 },
    { "com.aspiro.TIDAL",                       "tidal:",                   0 },
    { "com.google.ios.youtubemusic",            "youtubemusic:",            0 },
    { "com.google.ios.youtube",                 "youtube:",                 0 },
    { "com.qobuz.music",                        "https://open.qobuz.com/",  0 },
    { "com.deezer.Deezer",                      "deezer:",                  0 },
    { "com.soundcloud.TouchApp",                "soundcloud:",              0 },
    { "com.amazon.mp3.AmazonCloudPlayer",       "amznmp3:",                 0 },
    { "com.amazon.mp3.CloudPlayer",             "amznmp3:",                 0 },
    { "com.pandora",                            "pandora:",                 0 },
    { "com.siriusxm.siriusxmonline",            "sxm:",                     0 },
    { "com.clearchannel.iheartradio",           "iheartradio:",             0 },
    { "com.mixcloud.iphone",                    "mixcloud:",                0 },
    { "com.bandcamp.iosapp",                    "bandcamp:",                0 },
    { "com.rhapsody.iphone.Rhapsody3",          "rhapsody:",                0 },
    { "com.audiomack.iphone",                   "audiomack:",               0 },
    { "com.slacker.radio",                      "slacker:",                 0 },
    { "net.nugs.multiband",                     "nugs:",                    0 },
    { "com.myclassicworld.idagio.storeapp",     "idagio:",                  0 },

    /* CIS / RU (including App Store mirrors for Zvuk, VK, MTS, Litres) */
    { "ru.yandex.mobile.music",                 "yandexmusic:",             0 },
    { "ru.plus.bookmate",                       "https://books.yandex.ru/", 1 },
    { "com.music.vk",                           "vkmusic:",                 0 },
    { "com.vk.vkclient",                        "vk:",                      0 },
    { "com.zvooq.app",                          "https://open.zvuk.com/",   0 },
    { "audio.silazvuka",                        "https://open.zvuk.com/",   0 },
    { "com.sound.power",                        "https://open.zvuk.com/",   0 },
    { "me.soundapp.zvyk",                       "https://open.zvuk.com/",   0 },
    { "me.unisound.openplay",                   "https://open.zvuk.com/",   0 },
    { "ru.mts.mobile.music",                    "https://music.mts.ru/",    0 },
    { "by.mts.music",                           "https://music.mts.ru/",    0 },
    { "ru.litres.app",                          "https://www.litres.ru/",   1 },
    { "ru.litres.audio",                        "https://www.litres.ru/",   1 },
    { "ru.mts.books",                           "stroki:",                  1 },
    { "com.imobilco.Patephone",                 "patephone:",               1 },
    { "com.cronos.recordplayer",                "radiorecord:",             0 },

    /* Podcasts & Audiobooks */
    { "com.audible.iphone",                     "audible:",                 1 },
    { "fm.overcast.overcast",                   "overcast:",                1 },
    { "au.com.shiftyjelly.podcasts",            "pktc:",                    1 },
    { "co.supertop.Castro-2",                   "castro2:",                 1 },
    { "com.jamawkinaw.downcast",                "downcast:",                1 },
    { "ai.topicfinder.podcastdiscovery",        "snipd:",                   1 },
    { "com.podbean.app.podcast",                "podbean:",                 1 },
    { "fm.castbox.audiobook.radio.podcast",     "castbox:",                 0 },
    { "com.storytel.iphone",                    "https://www.storytel.com/", 1 },
    { "com.bookbeat.ios",                       "bookbeat:",                1 },
    { "com.nextory.nextoryapp",                 "nextory:",                 1 },
    { "com.overdrive.dewey",                    "libby:",                   1 },
    { "com.hoopladigital.hoopla",               "hoopladigital:",           0 },
    { "com.chipbooks.chirp",                    "chirp:",                   1 },
    { "com.tortugapower.audiobookplayer",       "bookplayer:",              1 },
    { "me.charlick.prismbooks",                 "prologue:",                1 },
    { "me.wehrfritz.plappa",                    "plappa:",                  1 },

    /* Hi-Fi / Local FLAC / Self-hosted */
    { "tv.plex.labs.plexamp",                   "plexamp:",                 0 },
    { "tv.plex.plexamp",                        "plexamp:",                 0 },
    { "com.roon.onthego",                       "roonarc:",                 0 },
    { "com.foobar2000.mobile",                  "foobar2000:",              0 },
    { "org.videolan.vlc-ios",                   "vlc:",                     0 },
    { "com.leshko.flap",                        "lsflap:",                  0 },
    { "com.leshko.cloudplayer",                 "lsevermusic:",             0 },
    { "com.neutroncode.NeutronMP",              "neutronmp:",               0 },
    { "com.adityarajveer.Marvis",               "marvis:",                  0 },
    { "dk.mbh.play-Sub",                        "playsub:",                 0 },
    { "com.reillywilkinson.NaviMus",            "arpeggi:",                 0 },
    { "com.synology.DSaudio",                   "dsaudio:",                 0 },

    /* Internet Radio */
    { "com.tunein.TuneInRadio",                 "tunein:",                  0 },
    { "com.alexanderben.RadioIn",               "tuneinpro:",               0 },
    { "fm.di.appleapp",                         "difm:",                    0 },
    { "io.radio",                               "radionet:",                0 },
    { "mobi.digitalminds.itunerfree",           "mytuner:",                 0 },
    { "com.simpleradio.SimpleRadioFree",        "simpleradio:",             0 },
    { "com.radioplayer.mobile",                 "radioplayer:",             0 },
    { "com.bbc.sounds",                         "bbcsounds:",               0 },
    { "de.ard.audiothek",                       "ardaudiothek:",            0 },

    /* Asia / MENA */
    { "com.tencent.QQMusic",                    "qqmusic:",                 0 },
    { "com.netease.cloudmusic",                 "orpheus:",                 0 },
    { "com.anghami.anghami",                    "anghami:",                 0 },
    { "com.Saavn.Saavn",                        "jiosaavn:",                0 },
    { "com.kkbox.kkboxs",                       "kkbox:",                   0 },
    { "com.kugou.iphone",                       "kugou:",                   0 },
    { "com.til.gaana",                          "gaana:",                   0 },
};

static const size_t k_media_nav_table_count =
    sizeof(k_media_nav_table) / sizeof(k_media_nav_table[0]);

/* Verified non-audio CarPlay bundle ID -> requestUI URL mappings (iOS DashBoard
 * built-in schemes and IPA-verified custom URL schemes that work when Enhanced
 * Integration is disabled / 0xAD01 state != 2). */
typedef struct {
    const char *bundle_id;
    const char *url;
    int         category_fallback; /* 1 = iOS resolves by category (e.g. maps:), not exact bundle */
} app_fallback_entry_t;

static const app_fallback_entry_t k_app_fallback_table[] = {
    { "com.apple.Maps",                         "maps:",        1 },
    { "com.apple.mobilephone",                  "mobilephone:", 0 },
    { "com.apple.MobileSMS",                    "messages:",    0 },
    { "com.waze.iphone",                        "waze:",        0 },
};

static const size_t k_app_fallback_table_count =
    sizeof(k_app_fallback_table) / sizeof(k_app_fallback_table[0]);

static pthread_mutex_t g_media_nav_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_active_bundle_id[MEDIA_NAV_BUNDLE_MAX];

static const uint16_t media_nav_msg_filter[] = {
    IAP2_MSG_NOW_PLAYING_UPDATE,
};

static int ascii_eq_ci(const char *a, const char *b) {
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb + ('a' - 'A'));
        if (ca != cb) return 0;
    }
    return *a == '\0' && *b == '\0';
}

static int ascii_starts_with_ci(const char *s, const char *prefix) {
    while (*prefix) {
        unsigned char cs = (unsigned char)*s++;
        unsigned char cp = (unsigned char)*prefix++;
        if (!cs) return 0;
        if (cs >= 'A' && cs <= 'Z') cs = (unsigned char)(cs + ('a' - 'A'));
        if (cp >= 'A' && cp <= 'Z') cp = (unsigned char)(cp + ('a' - 'A'));
        if (cs != cp) return 0;
    }
    return 1;
}

const char *media_nav_resolve_url(const char *bundle_id) {
    size_t i;
    if (!bundle_id || !bundle_id[0]) return MEDIA_NAV_FALLBACK_URL;
    for (i = 0; i < k_media_nav_table_count; i++) {
        if (ascii_eq_ci(bundle_id, k_media_nav_table[i].bundle_id)) {
            return k_media_nav_table[i].url;
        }
    }
    return MEDIA_NAV_FALLBACK_URL;
}

const char *media_nav_resolve_app_fallback_url(const char *bundle_id,
                                               int allow_category_fallback) {
    size_t i;
    if (!bundle_id || !bundle_id[0]) return NULL;
    for (i = 0; i < k_app_fallback_table_count; i++) {
        if (ascii_eq_ci(bundle_id, k_app_fallback_table[i].bundle_id)) {
            if (k_app_fallback_table[i].category_fallback && !allow_category_fallback) {
                return NULL;
            }
            return k_app_fallback_table[i].url;
        }
    }
    for (i = 0; i < k_media_nav_table_count; i++) {
        if (ascii_eq_ci(bundle_id, k_media_nav_table[i].bundle_id)) {
            return k_media_nav_table[i].url;
        }
    }
    return NULL;
}

int media_nav_is_spoken_app(const char *bundle_id) {
    size_t i;
    if (!bundle_id || !bundle_id[0]) return 0;
    for (i = 0; i < k_media_nav_table_count; i++) {
        if (ascii_eq_ci(bundle_id, k_media_nav_table[i].bundle_id)) {
            return k_media_nav_table[i].is_spoken ? 1 : 0;
        }
    }
    return 0;
}

int media_nav_extract_bundle_id(const uint8_t *payload, size_t payload_len,
                                char *out, size_t out_cap) {
    size_t off = 0;
    iap2_tlv_t group;
    if (!payload || !payload_len || !out || out_cap < 2) return 0;

    while (off < payload_len && iap2_parse_tlv(payload + off, payload_len - off, &group)) {
        if (group.id == IAP2_NP_GROUP_PLAYBACK) {
            size_t ioff = 0;
            iap2_tlv_t attr;
            while (ioff < group.value_len &&
                   iap2_parse_tlv(group.value + ioff, group.value_len - ioff, &attr)) {
                if (attr.id == IAP2_NP_ATTR_APP_BUNDLE_ID) {
                    const uint8_t *val = attr.value;
                    size_t n = attr.value_len;
                    const uint8_t *nul;
                    if (!val || n == 0) return 0;
                    nul = (const uint8_t *)memchr(val, '\0', n);
                    if (nul) n = (size_t)(nul - val);
                    while (n > 0 && (val[n - 1] == ' ' || val[n - 1] == '\t' ||
                                     val[n - 1] == '\r' || val[n - 1] == '\n')) {
                        n--;
                    }
                    if (n == 0 || n >= out_cap) return 0;
                    memcpy(out, val, n);
                    out[n] = '\0';
                    return 1;
                }
                ioff += attr.len;
            }
        }
        off += group.len;
    }
    return 0;
}

void media_nav_set_bundle_id(const char *bundle_id) {
    if (!bundle_id || !bundle_id[0]) return;
    pthread_mutex_lock(&g_media_nav_lock);
    if (strcmp(g_active_bundle_id, bundle_id) != 0) {
        safe_strcpy(g_active_bundle_id, bundle_id, sizeof(g_active_bundle_id));
        LOG_INFO(LOG_MODULE, "active media app: %s -> %s",
                 g_active_bundle_id, media_nav_resolve_url(g_active_bundle_id));
    }
    pthread_mutex_unlock(&g_media_nav_lock);
}

void media_nav_get_bundle_id(char *out, size_t out_cap) {
    if (!out || out_cap == 0) return;
    pthread_mutex_lock(&g_media_nav_lock);
    safe_strcpy(out, g_active_bundle_id, out_cap);
    pthread_mutex_unlock(&g_media_nav_lock);
}

void media_nav_clear_bundle_id(void) {
    pthread_mutex_lock(&g_media_nav_lock);
    g_active_bundle_id[0] = '\0';
    pthread_mutex_unlock(&g_media_nav_lock);
}

static bool media_nav_on_message(hook_context_t *ctx, const iap2_frame_t *frame) {
    char bundle[MEDIA_NAV_BUNDLE_MAX];
    if (!ctx || !frame) return false;
    if (ctx->direction != MSG_DIR_INCOMING || frame->msgid != IAP2_MSG_NOW_PLAYING_UPDATE)
        return false;
    if (media_nav_extract_bundle_id(frame->payload, frame->payload_len, bundle, sizeof(bundle))) {
        media_nav_set_bundle_id(bundle);
    }
    return false;
}

static void media_nav_on_state(hook_context_t *ctx, int event, void *data) {
    (void)ctx;
    (void)data;
    if (event == HOOK_EVENT_IDENTIFY_START || event == HOOK_EVENT_DISCONNECT) {
        media_nav_clear_bundle_id();
    }
}

static void media_nav_on_teardown(void *session, void *request, int reason) {
    (void)session;
    (void)reason;
    /* Only clear on full session teardown (request == NULL); selective stream
     * teardowns leave the CarPlay session and active player intact. */
    if (!request) {
        media_nav_clear_bundle_id();
    }
}

typedef int (*media_nav_request_ui_fn)(void *, const void *, void *, void *);
typedef void *(*media_nav_cf_str_fn)(void *, const char *, unsigned int);
typedef uint8_t (*media_nav_cf_equal_fn)(const void *, const void *);
typedef uint8_t (*media_nav_cf_get_cstr_fn)(const void *, char *, int, uint32_t);
typedef void (*media_nav_cf_release_fn)(const void *);

static int media_nav_dispatch_request_ui(
    media_nav_request_ui_fn real_fn,
    media_nav_cf_str_fn cf_str,
    media_nav_cf_equal_fn cf_equal,
    media_nav_cf_get_cstr_fn cf_get_cstr,
    media_nav_cf_release_fn cf_release,
    int applinks_state,
    void *session, const void *inURL, void *inCompletion, void *inContext)
{
    void *sentinel;
    int is_media;
    char bundle[MEDIA_NAV_BUNDLE_MAX];
    char url_buf[MEDIA_NAV_BUNDLE_MAX + 8];
    const char *target;
    void *rewritten;
    int rc;

    if (!real_fn) return MEDIA_NAV_UNSUPPORTED_ERR;
    if (!inURL || !cf_str || !cf_equal || !cf_release) {
        return real_fn(session, inURL, inCompletion, inContext);
    }

    sentinel = cf_str(NULL, MEDIA_NAV_SENTINEL_URL, MEDIA_NAV_CFENC_UTF8);
    if (!sentinel) {
        return real_fn(session, inURL, inCompletion, inContext);
    }
    is_media = cf_equal(inURL, sentinel);
    cf_release(sentinel);
    if (is_media) {
        media_nav_get_bundle_id(bundle, sizeof(bundle));
        target = media_nav_resolve_url(bundle);
        rewritten = cf_str(NULL, target, MEDIA_NAV_CFENC_UTF8);
        if (!rewritten) {
            LOG_WARN(LOG_MODULE, "CFStringCreateWithCString failed for '%s'", target);
            return real_fn(session, inURL, inCompletion, inContext);
        }
        LOG_INFO(LOG_MODULE, "requestUI media: bundle='%s' -> '%s'", bundle, target);
        rc = real_fn(session, rewritten, inCompletion, inContext);
        cf_release(rewritten);
        return rc;
    }

    /* When Enhanced Integration is not active (0xAD01 state != 2), iOS DashBoard
     * silently drops "app:<bundleID>" (and "app://<bundleID>") requests. Rewrite
     * known bundles to their verified non-EI URL scheme / Universal Link so
     * favorite presets still open. Allow category-level fallbacks (maps:) only
     * when iOS explicitly reported EI off/unavailable (state 0 or 1), avoiding
     * a pre-0xAD01 startup race when EI is actually enabled. */
    if (cf_get_cstr && cf_get_cstr(inURL, url_buf, (int)sizeof(url_buf), MEDIA_NAV_CFENC_UTF8)) {
        url_buf[sizeof(url_buf) - 1] = '\0';
        if (ascii_starts_with_ci(url_buf, "app:")) {
            const char *app_bundle = url_buf + 4;
            if (app_bundle[0] == '/' && app_bundle[1] == '/') {
                app_bundle += 2;
            }
            if (app_bundle[0] != '\0') {
                int explicit_ei_off;
                if (applinks_state == 2) {
                    LOG_INFO(LOG_MODULE, "requestUI app:%s (EI=2, pass-through)", app_bundle);
                    return real_fn(session, inURL, inCompletion, inContext);
                }
                explicit_ei_off = (applinks_state == 0 || applinks_state == 1);
                target = media_nav_resolve_app_fallback_url(app_bundle, explicit_ei_off);
                if (target) {
                    rewritten = cf_str(NULL, target, MEDIA_NAV_CFENC_UTF8);
                    if (!rewritten) {
                        LOG_WARN(LOG_MODULE, "CFStringCreateWithCString failed for '%s'", target);
                        return real_fn(session, inURL, inCompletion, inContext);
                    }
                    LOG_INFO(LOG_MODULE, "requestUI app:%s -> '%s' (EI state=%d fallback)",
                             app_bundle, target, applinks_state);
                    rc = real_fn(session, rewritten, inCompletion, inContext);
                    cf_release(rewritten);
                    return rc;
                }
                LOG_WARN(LOG_MODULE, "requestUI app:%s with EI state=%d (no non-EI fallback; iOS may drop)",
                         app_bundle, applinks_state);
            }
        }
    }

    return real_fn(session, inURL, inCompletion, inContext);
}

#ifdef MEDIA_NAV_HOOK_TESTING
int media_nav_test_dispatch(
    int (*real_fn)(void *, const void *, void *, void *),
    void *(*cf_str)(void *, const char *, unsigned int),
    uint8_t (*cf_equal)(const void *, const void *),
    void (*cf_release)(const void *),
    void *session, const void *inURL, void *inCompletion, void *inContext)
{
    return media_nav_dispatch_request_ui(
        real_fn, cf_str, cf_equal, NULL, cf_release, -1,
        session, inURL, inCompletion, inContext);
}

int media_nav_test_dispatch_ex(
    int (*real_fn)(void *, const void *, void *, void *),
    void *(*cf_str)(void *, const char *, unsigned int),
    uint8_t (*cf_equal)(const void *, const void *),
    uint8_t (*cf_get_cstr)(const void *, char *, int, uint32_t),
    void (*cf_release)(const void *),
    int applinks_state,
    void *session, const void *inURL, void *inCompletion, void *inContext)
{
    return media_nav_dispatch_request_ui(
        real_fn, cf_str, cf_equal, cf_get_cstr, cf_release, applinks_state,
        session, inURL, inCompletion, inContext);
}

size_t media_nav_test_table_count(void) { return k_media_nav_table_count; }
const char *media_nav_test_table_bundle(size_t i) { return k_media_nav_table[i].bundle_id; }
const char *media_nav_test_table_url(size_t i) { return k_media_nav_table[i].url; }
size_t media_nav_test_app_fallback_count(void) { return k_app_fallback_table_count; }
const char *media_nav_test_app_fallback_bundle(size_t i) { return k_app_fallback_table[i].bundle_id; }
const char *media_nav_test_app_fallback_url(size_t i) { return k_app_fallback_table[i].url; }
#else
HOOK_EXPORT int AirPlayReceiverSessionRequestUI(void *session, const void *inURL,
                                                void *inCompletion, void *inContext)
{
    static media_nav_request_ui_fn real_fn;
    static media_nav_cf_str_fn cf_str;
    static media_nav_cf_equal_fn cf_equal;
    static media_nav_cf_get_cstr_fn cf_get_cstr;
    static media_nav_cf_release_fn cf_release;

    hook_framework_init();
    if (!real_fn) {
        real_fn = (media_nav_request_ui_fn)dlsym(RTLD_NEXT, "AirPlayReceiverSessionRequestUI");
    }
    if (!real_fn) {
        LOG_ERROR(LOG_MODULE, "AirPlayReceiverSessionRequestUI real==NULL");
        return MEDIA_NAV_UNSUPPORTED_ERR;
    }
    if (!inURL) {
        return real_fn(session, inURL, inCompletion, inContext);
    }
    if (!cf_str) cf_str = (media_nav_cf_str_fn)dlsym(RTLD_DEFAULT, "CFStringCreateWithCString");
    if (!cf_equal) cf_equal = (media_nav_cf_equal_fn)dlsym(RTLD_DEFAULT, "CFEqual");
    if (!cf_get_cstr) cf_get_cstr = (media_nav_cf_get_cstr_fn)dlsym(RTLD_DEFAULT, "CFStringGetCString");
    if (!cf_release) cf_release = (media_nav_cf_release_fn)dlsym(RTLD_DEFAULT, "CFRelease");

    return media_nav_dispatch_request_ui(
        real_fn, cf_str, cf_equal, cf_get_cstr, cf_release, applinks_get_state(),
        session, inURL, inCompletion, inContext);
}
#endif

const hook_module_def_t media_nav_module_def = {
    .name = "media_nav",
    .priority = HOOK_PRIORITY_NORMAL,
    .msg_filter = media_nav_msg_filter,
    .msg_filter_count = sizeof(media_nav_msg_filter) / sizeof(media_nav_msg_filter[0]),
    .on_message = media_nav_on_message,
    .on_state = media_nav_on_state,
    .airplay = {
        .on_teardown = media_nav_on_teardown,
    },
};
