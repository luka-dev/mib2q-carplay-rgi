/*
 * Music app - see music_app_hook.h.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
#include "music_app_hook.h"
#include "media_nav_hook.h"
#include "../framework/bus.h"
#include "../framework/bus_protocol.h"

#include <pthread.h>
#include <string.h>

DEFINE_LOG_MODULE(MUSICAPP);

#define IDENT_MESSAGES_SENT     6u
#define LIBRARY_GROUP           0u  /* 0x4C01, one per library */
#define LIBRARY_UUID            1u  /* also parameter 0 of 0x4C06 */
#define LIBRARY_TYPE            2u
#define LIBRARY_TYPE_LOCAL      0u  /* the phone's own, not Apple Music Radio */
#define LIBRARY_UUID_MAX        128

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_declared;                     /* Identification lists 0x4C06 */
static bool g_wanted;                       /* start it once the library is known */
static char g_app[MEDIA_NAV_BUNDLE_MAX];
static char g_library[LIBRARY_UUID_MAX];

static const uint16_t music_app_msg_filter[] = {
    IAP2_MSG_NOW_PLAYING_UPDATE, IAP2_MSG_MEDIA_LIBRARY_INFO
};

/* The caller holds g_lock: events must leave in the order of the changes. */
static void report_locked(void) {
    uint8_t out[2 + MEDIA_NAV_BUNDLE_MAX];
    size_t n = strlen(g_app);
    out[0] = (uint8_t)media_nav_app_kind(g_app);
    out[1] = g_declared ? 1 : 0;
    memcpy(out + 2, g_app, n);
    bus_send(EVT_PLAYBACK_APP, BUS_FLAG_BINARY | BUS_FLAG_STICKY, out, (uint32_t)(2 + n));
}

static void play_library(const char *library) {
    uint8_t payload[LIBRARY_UUID_MAX + 8];
    size_t n = iap2_build_tlv_str(payload, sizeof(payload), 0, library);
    if (!n || hook_inject_message(IAP2_MSG_PLAY_MEDIA_LIBRARY_CURRENT, payload, n) != HOOK_OK)
        LOG_WARN(LOG_MODULE, "Music app start not sent");
    else
        LOG_INFO(LOG_MODULE, "asked the Music app to play on");
}

static void on_libraries(const iap2_frame_t *frame) {
    char library[LIBRARY_UUID_MAX];
    bool wanted;
    size_t off = 0;
    iap2_tlv_t group, uuid, type;
    library[0] = '\0';
    while (off < frame->payload_len &&
           iap2_parse_tlv(frame->payload + off, frame->payload_len - off, &group)) {
        off += group.len;
        if (group.id != LIBRARY_GROUP ||
            !iap2_find_tlv(group.value, group.value_len, LIBRARY_TYPE, &type) ||
            type.value_len != 1 || type.value[0] != LIBRARY_TYPE_LOCAL ||
            !iap2_find_tlv(group.value, group.value_len, LIBRARY_UUID, &uuid)) continue;
        if (uuid.value_len < 2 || uuid.value_len > sizeof(library) ||
            uuid.value[uuid.value_len - 1] != '\0') continue;
        memcpy(library, uuid.value, uuid.value_len);
        break;
    }
    pthread_mutex_lock(&g_lock);
    safe_strcpy(g_library, library, sizeof(g_library));
    wanted = g_wanted && library[0];
    if (wanted) g_wanted = false;
    pthread_mutex_unlock(&g_lock);
    LOG_INFO(LOG_MODULE, "media library %s", library[0] ? "known" : "not offered");
    if (wanted) play_library(library);
}

static bool music_app_on_message(hook_context_t *ctx, const iap2_frame_t *frame) {
    char app[MEDIA_NAV_BUNDLE_MAX];
    if (!ctx || !frame || ctx->direction != MSG_DIR_INCOMING || !frame->payload) return false;
    if (frame->msgid == IAP2_MSG_MEDIA_LIBRARY_INFO) {
        on_libraries(frame);
    } else if (frame->msgid == IAP2_MSG_NOW_PLAYING_UPDATE &&
               media_nav_extract_bundle_id(frame->payload, frame->payload_len, app, sizeof(app))) {
        pthread_mutex_lock(&g_lock);
        if (strcmp(app, g_app) != 0) {
            safe_strcpy(g_app, app, sizeof(g_app));
            report_locked();
        }
        pthread_mutex_unlock(&g_lock);
    }
    return false;
}

static size_t music_app_on_identify(hook_context_t *ctx, uint8_t *buf, size_t len, size_t max_len) {
    iap2_tlv_t sent;
    bool declared = false;
    size_t i;
    (void)ctx; (void)max_len;
    if (!buf || len < 6) return len;
    if (iap2_find_tlv(buf + 6, len - 6, IDENT_MESSAGES_SENT, &sent))
        for (i = 0; i + 1 < sent.value_len; i += 2)
            if (read_be16(sent.value + i) == IAP2_MSG_PLAY_MEDIA_LIBRARY_CURRENT) declared = true;
    pthread_mutex_lock(&g_lock);
    g_wanted = false;
    g_library[0] = '\0';
    if (declared != g_declared) {
        g_declared = declared;
        report_locked();
    }
    pthread_mutex_unlock(&g_lock);
    return len;
}

static void music_app_on_state(hook_context_t *ctx, int event, void *data) {
    (void)ctx; (void)data;
    if (event != HOOK_EVENT_IDENTIFY_START && event != HOOK_EVENT_DISCONNECT) return;
    pthread_mutex_lock(&g_lock);
    g_declared = g_wanted = false;
    g_app[0] = g_library[0] = '\0';
    report_locked();
    pthread_mutex_unlock(&g_lock);
}

static void music_app_on_cmd(uint16_t type, uint8_t flags, const uint8_t *p, uint32_t len, void *ctx) {
    char library[LIBRARY_UUID_MAX];
    bool declared;
    (void)type; (void)flags; (void)p; (void)len; (void)ctx;
    pthread_mutex_lock(&g_lock);
    declared = g_declared;
    safe_strcpy(library, g_library, sizeof(library));
    g_wanted = declared && !library[0];
    pthread_mutex_unlock(&g_lock);
    if (!declared) return;
    if (library[0]) play_library(library);
    else if (hook_inject_message(IAP2_MSG_MEDIA_LIBRARY_INFO_START, NULL, 0) != HOOK_OK)
        LOG_WARN(LOG_MODULE, "media library not asked for");
}

static void music_app_init(void) {
    bus_set_sticky(EVT_PLAYBACK_APP, true);
    pthread_mutex_lock(&g_lock);
    report_locked();
    pthread_mutex_unlock(&g_lock);
    bus_on(CMD_MUSIC_START, music_app_on_cmd, NULL);
}

static void music_app_shutdown(void) {
    bus_off(CMD_MUSIC_START);
}

const hook_module_def_t music_app_module_def = {
    .name = "music_app",
    .priority = HOOK_PRIORITY_NORMAL,
    .msg_filter = music_app_msg_filter,
    .msg_filter_count = sizeof(music_app_msg_filter) / sizeof(music_app_msg_filter[0]),
    .on_message = music_app_on_message,
    .on_identify = music_app_on_identify,
    .on_state = music_app_on_state,
    .on_init = music_app_init,
    .on_shutdown = music_app_shutdown,
};
