/*
 * Playback position - see seek_hook.h.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
#include "seek_hook.h"
#include "../framework/bus.h"
#include "../framework/bus_protocol.h"

#include <pthread.h>

DEFINE_LOG_MODULE(SEEK);

#define IDENT_MESSAGES_SENT             6u
#define NP_GROUP_PLAYBACK               1u
#define NP_ATTR_SET_ELAPSED_AVAILABLE   13u

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_declared;     /* Identification lists 0x5003 */
static bool g_available;    /* last SetElapsedTimeAvailable */

static const uint16_t seek_msg_filter[] = { IAP2_MSG_NOW_PLAYING_UPDATE };

/* The caller holds g_lock: events must leave in the order of the changes. */
static void set_locked(bool declared, bool available) {
    uint8_t before = g_declared && g_available, ready = declared && available;
    g_declared = declared;
    g_available = available;
    if (ready != before)
        bus_send(EVT_SEEK_READY, BUS_FLAG_BINARY | BUS_FLAG_STICKY, &ready, sizeof(ready));
}

static bool seek_on_message(hook_context_t *ctx, const iap2_frame_t *frame) {
    iap2_tlv_t group, attr;
    if (!ctx || !frame || ctx->direction != MSG_DIR_INCOMING ||
        frame->msgid != IAP2_MSG_NOW_PLAYING_UPDATE || !frame->payload) return false;
    if (iap2_find_tlv(frame->payload, frame->payload_len, NP_GROUP_PLAYBACK, &group) &&
        iap2_find_tlv(group.value, group.value_len, NP_ATTR_SET_ELAPSED_AVAILABLE, &attr) &&
        attr.value_len == 1) {
        pthread_mutex_lock(&g_lock);
        set_locked(g_declared, attr.value[0] != 0);
        pthread_mutex_unlock(&g_lock);
    }
    return false;
}

static size_t seek_on_identify(hook_context_t *ctx, uint8_t *buf, size_t len, size_t max_len) {
    iap2_tlv_t sent;
    bool declared = false;
    size_t i;
    (void)ctx; (void)max_len;
    if (!buf || len < 6) return len;
    if (iap2_find_tlv(buf + 6, len - 6, IDENT_MESSAGES_SENT, &sent))
        for (i = 0; i + 1 < sent.value_len; i += 2)
            if (read_be16(sent.value + i) == IAP2_MSG_SET_NOW_PLAYING) declared = true;
    pthread_mutex_lock(&g_lock);
    set_locked(declared, g_available);
    pthread_mutex_unlock(&g_lock);
    return len;
}

static void seek_on_state(hook_context_t *ctx, int event, void *data) {
    (void)ctx; (void)data;
    if (event != HOOK_EVENT_IDENTIFY_START && event != HOOK_EVENT_DISCONNECT) return;
    pthread_mutex_lock(&g_lock);
    set_locked(false, false);
    pthread_mutex_unlock(&g_lock);
}

static void seek_on_cmd(uint16_t type, uint8_t flags, const uint8_t *p, uint32_t len, void *ctx) {
    uint8_t payload[8];
    bool ready;
    size_t n;
    (void)type; (void)flags; (void)ctx;
    if (!p || len != 4) return;
    pthread_mutex_lock(&g_lock);
    ready = g_declared && g_available;
    pthread_mutex_unlock(&g_lock);
    if (!ready) return;
    n = iap2_build_tlv(payload, sizeof(payload), 0, p, 4);
    if (!n || hook_inject_message(IAP2_MSG_SET_NOW_PLAYING, payload, n) != HOOK_OK)
        LOG_WARN(LOG_MODULE, "playback position not sent");
}

static void seek_init(void) {
    uint8_t ready = 0;
    bus_set_sticky(EVT_SEEK_READY, true);
    bus_send(EVT_SEEK_READY, BUS_FLAG_BINARY | BUS_FLAG_STICKY, &ready, sizeof(ready));
    bus_on(CMD_SEEK_TO, seek_on_cmd, NULL);
}

static void seek_shutdown(void) {
    bus_off(CMD_SEEK_TO);
}

const hook_module_def_t seek_module_def = {
    .name = "seek",
    .priority = HOOK_PRIORITY_NORMAL,
    .msg_filter = seek_msg_filter,
    .msg_filter_count = sizeof(seek_msg_filter) / sizeof(seek_msg_filter[0]),
    .on_message = seek_on_message,
    .on_identify = seek_on_identify,
    .on_state = seek_on_state,
    .on_init = seek_init,
    .on_shutdown = seek_shutdown,
};
