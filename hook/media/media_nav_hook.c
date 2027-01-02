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
} media_nav_entry_t;

/* Verified CarPlay audio app PlaybackAppBundleID -> requestUI URL mappings
 * (custom URL schemes and AASA-verified Universal Links; iOS DashBoard opens
 * both via -[DBDashboard _handleSessionURL:] without Enhanced Integration). */
static const media_nav_entry_t k_media_nav_table[] = {
    /* Apple */
    { "com.apple.Music",                        "music:" },
    { "com.apple.music.classical",              "classical:" },
    { "com.apple.podcasts",                     "podcasts:" },
    { "com.apple.iBooks",                       "ibooks:" },

    /* Global Streaming */
    { "com.spotify.client",                     "spotify:" },
    { "com.aspiro.TIDAL",                       "tidal:" },
    { "com.google.ios.youtubemusic",            "youtubemusic:" },
    { "com.google.ios.youtube",                 "youtube:" },
    { "com.qobuz.music",                        "https://open.qobuz.com/" },
    { "com.deezer.Deezer",                      "deezer:" },
    { "com.soundcloud.TouchApp",                "soundcloud:" },
    { "com.amazon.mp3.AmazonCloudPlayer",       "amznmp3:" },
    { "com.amazon.mp3.CloudPlayer",             "amznmp3:" },
    { "com.pandora",                            "pandora:" },
    { "com.siriusxm.siriusxmonline",            "sxm:" },
    { "com.clearchannel.iheartradio",           "iheartradio:" },
    { "com.mixcloud.iphone",                    "mixcloud:" },
    { "com.bandcamp.iosapp",                    "bandcamp:" },
    { "com.rhapsody.iphone.Rhapsody3",          "rhapsody:" },
    { "com.audiomack.iphone",                   "audiomack:" },
    { "com.slacker.radio",                      "slacker:" },
    { "net.nugs.multiband",                     "nugs:" },
    { "com.myclassicworld.idagio.storeapp",     "idagio:" },

    /* CIS / RU (including App Store mirrors for Zvuk, VK, MTS, Litres) */
    { "ru.yandex.mobile.music",                 "yandexmusic:" },
    { "ru.plus.bookmate",                       "https://books.yandex.ru/" },
    { "com.music.vk",                           "vkmusic:" },
    { "com.vk.vkclient",                        "vk:" },
    { "com.zvooq.app",                          "https://open.zvuk.com/" },
    { "audio.silazvuka",                        "https://open.zvuk.com/" },
    { "com.sound.power",                        "https://open.zvuk.com/" },
    { "me.soundapp.zvyk",                       "https://open.zvuk.com/" },
    { "me.unisound.openplay",                   "https://open.zvuk.com/" },
    { "ru.mts.mobile.music",                    "https://music.mts.ru/" },
    { "by.mts.music",                           "https://music.mts.ru/" },
    { "ru.litres.app",                          "https://www.litres.ru/" },
    { "ru.litres.audio",                        "https://www.litres.ru/" },
    { "ru.mts.books",                           "stroki:" },
    { "com.imobilco.Patephone",                 "patephone:" },
    { "com.cronos.recordplayer",                "radiorecord:" },

    /* Podcasts & Audiobooks */
    { "com.audible.iphone",                     "audible:" },
    { "fm.overcast.overcast",                   "overcast:" },
    { "au.com.shiftyjelly.podcasts",            "pktc:" },
    { "co.supertop.Castro-2",                   "castro2:" },
    { "com.jamawkinaw.downcast",                "downcast:" },
    { "ai.topicfinder.podcastdiscovery",        "snipd:" },
    { "com.podbean.app.podcast",                "podbean:" },
    { "fm.castbox.audiobook.radio.podcast",     "castbox:" },
    { "com.storytel.iphone",                    "https://www.storytel.com/" },
    { "com.bookbeat.ios",                       "bookbeat:" },
    { "com.nextory.nextoryapp",                 "nextory:" },
    { "com.overdrive.dewey",                    "libby:" },
    { "com.hoopladigital.hoopla",               "hoopladigital:" },
    { "com.chipbooks.chirp",                    "chirp:" },
    { "com.tortugapower.audiobookplayer",       "bookplayer:" },
    { "me.charlick.prismbooks",                 "prologue:" },
    { "me.wehrfritz.plappa",                    "plappa:" },

    /* Hi-Fi / Local FLAC / Self-hosted */
    { "tv.plex.labs.plexamp",                   "plexamp:" },
    { "tv.plex.plexamp",                        "plexamp:" },
    { "com.roon.onthego",                       "roonarc:" },
    { "com.foobar2000.mobile",                  "foobar2000:" },
    { "org.videolan.vlc-ios",                   "vlc:" },
    { "com.leshko.flap",                        "lsflap:" },
    { "com.leshko.cloudplayer",                 "lsevermusic:" },
    { "com.neutroncode.NeutronMP",              "neutronmp:" },
    { "com.adityarajveer.Marvis",               "marvis:" },
    { "dk.mbh.play-Sub",                        "playsub:" },
    { "com.reillywilkinson.NaviMus",            "arpeggi:" },
    { "com.synology.DSaudio",                   "dsaudio:" },

    /* Internet Radio */
    { "com.tunein.TuneInRadio",                 "tunein:" },
    { "com.alexanderben.RadioIn",               "tuneinpro:" },
    { "fm.di.appleapp",                         "difm:" },
    { "io.radio",                               "radionet:" },
    { "mobi.digitalminds.itunerfree",           "mytuner:" },
    { "com.simpleradio.SimpleRadioFree",        "simpleradio:" },
    { "com.radioplayer.mobile",                 "radioplayer:" },
    { "com.bbc.sounds",                         "bbcsounds:" },
    { "de.ard.audiothek",                       "ardaudiothek:" },

    /* Asia / MENA */
    { "com.tencent.QQMusic",                    "qqmusic:" },
    { "com.netease.cloudmusic",                 "orpheus:" },
    { "com.anghami.anghami",                    "anghami:" },
    { "com.Saavn.Saavn",                        "jiosaavn:" },
    { "com.kkbox.kkboxs",                       "kkbox:" },
    { "com.kugou.iphone",                       "kugou:" },
    { "com.til.gaana",                          "gaana:" },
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

/* Apps whose sound is private, first of all voice messages.  A longer bundle ID below one of
 * these (an extension) counts too. */
static const char *const k_message_apps[] = {
    "com.apple.MobileSMS",
    "com.apple.VoiceMemos",
    "com.apple.mobilephone",
    "net.whatsapp.WhatsApp",
    "net.whatsapp.WhatsAppSMB",
    "ph.telegra.Telegraph",
    "org.whispersystems.signal",
    "com.facebook.Messenger",
    "com.burbn.instagram",
    "com.toyopagroup.picaboo",
    "com.hammerandchisel.discord",
    "com.tencent.xin",
    "jp.naver.line",
    "com.viber",
};

int media_nav_app_kind(const char *bundle_id) {
    size_t i;
    if (!bundle_id || !bundle_id[0]) return MEDIA_APP_UNKNOWN;
    for (i = 0; i < k_media_nav_table_count; i++)
        if (ascii_eq_ci(bundle_id, k_media_nav_table[i].bundle_id)) return MEDIA_APP_AUDIO;
    for (i = 0; i < sizeof(k_message_apps) / sizeof(k_message_apps[0]); i++) {
        char head[MEDIA_NAV_BUNDLE_MAX];
        size_t n = strlen(k_message_apps[i]);
        if (strlen(bundle_id) < n || (bundle_id[n] != '\0' && bundle_id[n] != '.')) continue;
        memcpy(head, bundle_id, n);
        head[n] = '\0';
        if (ascii_eq_ci(head, k_message_apps[i])) return MEDIA_APP_MESSAGES;
    }
    return MEDIA_APP_OTHER;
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
