/*
 * Destination Information Hook Module Implementation
 *
 * Protocol flow (Apple iAP2 Destination Information):
 *   1. dio_manager.json declares:
 *        MessagesSentByAccessory:    0x10DA, 0x10DC, 0x10DD
 *        MessagesReceivedFromDevice: 0x10DB
 *   2. IdentificationInformation (0x1D01) carries VehicleInformationComponent
 *      (TLV 20) with MapsDisplayName (sub-TLV 6, e.g. "Audi").  vehicle_hook
 *      already emits this when it creates component 20; this module acts as a
 *      fallback when stock already has component 20 without sub-TLV 6 or when
 *      vehicle status is disabled.
 *   3. On IdentifyAccepted (HOOK_EVENT_IDENTIFY_OK), send StartDestinationInformation
 *      (0x10DA) with an empty payload so iOS exposes the external-maps handoff.
 *   4. On incoming DestinationInformation (0x10DB):
 *        - Always log a compact hex dump so first-time car traces verify exact
 *          iOS TLV IDs and coordinate encoding without needing carplay_verbose.
 *        - Parse UniqueIdentifier, DisplayName, and CenterCoordinate / EntryPoint
 *          (Latitude, Longitude).
 *        - Reply immediately with DestinationInformationStatus (0x10DD) well
 *          inside Apple's 3-second deadline.
 *        - Publish EVT_DESTINATION (non-sticky text) on CarplayBus so Java's
 *          DestinationSharingModule hands it to Audi NaviADBService.
 *   5. On disconnect, send StopDestinationInformation (0x10DC) if started.
 *
 * Environment overrides (optional):
 *   IAP2_DESTINATION_SHARING=0   disable the module completely
 *   IAP2_MAPS_DISPLAY_NAME=...   override MapsDisplayName (default "Audi")
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */

#include "dest_hook.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

DEFINE_LOG_MODULE(DEST);

/* Identify TLVs */
#define IDENT_LIST_SENT                 6
#define IDENT_LIST_RECV                 7
#define IDENT_VEHICLE_INFORMATION       20
#define VEH_INFO_SUB_COMP_ID            0
#define VEH_INFO_SUB_NAME               1
#define VEH_INFO_SUB_MAPS_DISPLAY_NAME  6
#define DEST_VEH_INFO_COMP_ID           0x0F20

/* DestinationInformation (0x10DB) top-level TLVs */
#define DEST_TLV_UNIQUE_ID              0x0000
#define DEST_TLV_DISPLAY_NAME           0x0001
#define DEST_TLV_CENTER_COORD           0x0002
#define DEST_TLV_ADDRESS                0x0003
#define DEST_TLV_ENTRY_POINT            0x0004

/* Coordinate group sub-TLVs */
#define COORD_TLV_LATITUDE              0x0000
#define COORD_TLV_LONGITUDE             0x0001

/* DestinationInformationStatus (0x10DD) TLVs (verified against iOS accessoryd
 * _iap2_destinationSharing_DestinationInformationStatus):
 *   0x0000: UniqueIdentifier (utf8)
 *   0x0001: FailureOccurred (presence flag -> sets failure=1)
 *   0x0002: ParametersSuccessfullyUsed (group of void sub-TLVs: 2=CenterCoordinate,
 *           3=Address, 4=EntryPoint -> populates non-nil supportedParams CFArray) */
#define STATUS_TLV_UNIQUE_ID            0x0000
#define STATUS_TLV_FAILURE              0x0001
#define STATUS_TLV_PARAMS_USED          0x0002

static const uint16_t dest_msg_filter[] = {
    IAP2_MSG_DEST_INFO,
};

static pthread_mutex_t g_dest_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_dest_enabled = true;
static bool g_dest_declared = false;
static bool g_dest_started = false;
static uint32_t g_dest_gen = 0;
static char g_maps_display_name[64] = "Audi";

/* ---------------- pure helpers ---------------- */

static bool read_coord_value(const uint8_t* p, size_t len, double* out) {
    if (!p || !out) return false;
    if (len == 4) {
        /* Apple iAP2 DestinationInformation encodes lat/lon as signed 32-bit
         * big-endian Q10.22 fixed-point degrees (raw / 2^22). */
        uint32_t u = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                     ((uint32_t)p[2] <<  8) |  (uint32_t)p[3];
        int32_t s = (int32_t)u;
        *out = (double)s / 4194304.0;
        return true;
    }
    if (len == 8) {
        uint64_t bits =
            ((uint64_t)p[0] << 56) | ((uint64_t)p[1] << 48) |
            ((uint64_t)p[2] << 40) | ((uint64_t)p[3] << 32) |
            ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) |
            ((uint64_t)p[6] <<  8) |  (uint64_t)p[7];
        double v = 0.0;
        memcpy(&v, &bits, sizeof(v));
        if (isnan(v) || isinf(v)) return false;
        *out = v;
        return true;
    }
    return false;
}

static void copy_tlv_str(const iap2_tlv_t* t, char* dst, size_t cap) {
    if (!t || !dst || cap == 0) return;
    size_t n = t->value_len;
    while (n > 0 && t->value[n - 1] == '\0') n--;
    if (n >= cap) n = cap - 1;
    if (n > 0) memcpy(dst, t->value, n);
    dst[n] = '\0';
}

static bool valid_coords(double lat, double lon) {
    if (isnan(lat) || isnan(lon) || isinf(lat) || isinf(lon)) return false;
    if (lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) return false;
    /* Reject exact (0, 0) as uninitialized coordinate sentinel. */
    if (lat == 0.0 && lon == 0.0) return false;
    return true;
}

static bool parse_coord_group(const uint8_t* data, size_t len,
                              double* lat_out, double* lon_out) {
    iap2_tlv_t sub;
    size_t off = 0;
    bool have_lat = false, have_lon = false;
    double lat = 0.0, lon = 0.0;

    while (data && off < len && iap2_parse_tlv(data + off, len - off, &sub)) {
        if (sub.id == COORD_TLV_LATITUDE && read_coord_value(sub.value, sub.value_len, &lat)) {
            have_lat = true;
        } else if (sub.id == COORD_TLV_LONGITUDE && read_coord_value(sub.value, sub.value_len, &lon)) {
            have_lon = true;
        }
        off += sub.len;
    }
    if (have_lat && have_lon && valid_coords(lat, lon)) {
        *lat_out = lat;
        *lon_out = lon;
        return true;
    }
    return false;
}

bool dest_parse_info(const uint8_t* payload, size_t len, dest_info_t* out) {
    if (!payload || !out) return false;
    memset(out, 0, sizeof(*out));

    iap2_tlv_t t;
    size_t off = 0;
    bool have_center = false;
    bool have_entry = false;
    double entry_lat = 0.0, entry_lon = 0.0;

    while (off < len && iap2_parse_tlv(payload + off, len - off, &t)) {
        switch (t.id) {
            case DEST_TLV_UNIQUE_ID:
                copy_tlv_str(&t, out->uid, sizeof(out->uid));
                out->has_uid = (out->uid[0] != '\0');
                break;
            case DEST_TLV_DISPLAY_NAME:
                copy_tlv_str(&t, out->name, sizeof(out->name));
                out->has_name = (out->name[0] != '\0');
                break;
            case DEST_TLV_CENTER_COORD:
                if (parse_coord_group(t.value, t.value_len, &out->latitude, &out->longitude)) {
                    have_center = true;
                }
                break;
            case DEST_TLV_ENTRY_POINT:
                if (parse_coord_group(t.value, t.value_len, &entry_lat, &entry_lon)) {
                    have_entry = true;
                }
                break;
            default:
                break;
        }
        off += t.len;
    }

    if (!have_center && have_entry) {
        out->latitude = entry_lat;
        out->longitude = entry_lon;
        have_center = true;
    }
    out->has_coords = have_center;
    return out->has_coords;
}

size_t dest_build_status(uint8_t* out, size_t out_max, const char* uid, bool success) {
    if (!out || out_max < 8) return 0;
    size_t off = 0;
    size_t w;

    if (uid && uid[0] != '\0') {
        w = iap2_build_tlv_str(out + off, out_max - off, STATUS_TLV_UNIQUE_ID, uid);
        if (w == 0) return 0;
        off += w;
    }

    if (success) {
        /* ParametersSuccessfullyUsed (0x0002): group containing 0-byte void
         * sub-TLV 0x0002 (CenterCoordinate).  Do NOT emit 0x0001 (FailureOccurred). */
        uint8_t sub[4];
        size_t sub_len = iap2_build_tlv(sub, sizeof(sub), DEST_TLV_CENTER_COORD, NULL, 0);
        if (sub_len == 0) return 0;
        w = iap2_build_tlv(out + off, out_max - off, STATUS_TLV_PARAMS_USED, sub, sub_len);
        if (w == 0) return 0;
        off += w;
    } else {
        /* FailureOccurred (0x0001) + empty 0x0002 group so iOS accessoryd
         * allocates a non-nil CFArray for supportedParams (avoids wifid crash). */
        w = iap2_build_tlv(out + off, out_max - off, STATUS_TLV_FAILURE, NULL, 0);
        if (w == 0) return 0;
        off += w;
        w = iap2_build_tlv(out + off, out_max - off, STATUS_TLV_PARAMS_USED, NULL, 0);
        if (w == 0) return 0;
        off += w;
    }
    return off;
}

static bool identify_lists_msg(const uint8_t* buf, size_t len, uint16_t list, uint16_t id) {
    iap2_tlv_t t;
    size_t i;
    if (!buf || len < 6) return false;
    if (!iap2_find_tlv(buf + 6, len - 6, list, &t)) return false;
    for (i = 0; i + 1 < t.value_len; i += 2) {
        if ((uint16_t)((t.value[i] << 8) | t.value[i + 1]) == id) return true;
    }
    return false;
}

size_t dest_patch_identify_buf(uint8_t* buf, size_t len, size_t max_len,
                               const char* maps_display_name, size_t* needed) {
    if (needed) *needed = len;
    if (!buf || len < 6 || !maps_display_name || !maps_display_name[0]) return len;

    uint16_t info_len = 0;
    size_t info_rel = iap2_find_tlv_offset(buf + 6, len - 6, IDENT_VEHICLE_INFORMATION, &info_len);

    if (info_len >= 4) {
        size_t info_off = 6 + info_rel;
        iap2_tlv_t sub;
        if (iap2_find_tlv(buf + info_off + 4, (size_t)info_len - 4,
                          VEH_INFO_SUB_MAPS_DISPLAY_NAME, &sub)) {
            return len; /* MapsDisplayName already present */
        }

        uint8_t add_sub[96];
        size_t add_len = iap2_build_tlv_str(add_sub, sizeof(add_sub),
                                            VEH_INFO_SUB_MAPS_DISPLAY_NAME, maps_display_name);
        if (add_len == 0) return len;

        size_t new_len = len + add_len;
        if (needed) *needed = new_len;
        if (new_len > max_len) return len;

        size_t insert_at = info_off + info_len;
        size_t tail_len = len - insert_at;
        if (tail_len > 0) memmove(buf + insert_at + add_len, buf + insert_at, tail_len);
        memcpy(buf + insert_at, add_sub, add_len);
        write_be16(buf + info_off, (uint16_t)(info_len + add_len));
        write_be16(buf + 2, (uint16_t)new_len);
        return new_len;
    }

    /* No VehicleInformationComponent yet: append a minimal one with MapsDisplayName. */
    uint8_t body[128];
    size_t boff = 0, w;
    w = iap2_build_tlv_u16(body + boff, sizeof(body) - boff, VEH_INFO_SUB_COMP_ID, DEST_VEH_INFO_COMP_ID);
    if (!w) return len;
    boff += w;
    w = iap2_build_tlv_str(body + boff, sizeof(body) - boff, VEH_INFO_SUB_NAME, "Vehicle");
    if (!w) return len;
    boff += w;
    w = iap2_build_tlv_str(body + boff, sizeof(body) - boff, VEH_INFO_SUB_MAPS_DISPLAY_NAME, maps_display_name);
    if (!w) return len;
    boff += w;

    uint8_t comp[140];
    size_t comp_len = iap2_build_tlv(comp, sizeof(comp), IDENT_VEHICLE_INFORMATION, body, boff);
    if (!comp_len) return len;

    size_t new_len = len + comp_len;
    if (needed) *needed = new_len;
    if (new_len > max_len) return len;

    memcpy(buf + len, comp, comp_len);
    write_be16(buf + 2, (uint16_t)new_len);
    return new_len;
}

/* ---------------- module callbacks ---------------- */

static void dest_init(void) {
    const char* env_en = getenv("IAP2_DESTINATION_SHARING");
    if (env_en && (strcmp(env_en, "0") == 0 || strcmp(env_en, "no") == 0)) {
        g_dest_enabled = false;
    }
    const char* env_name = getenv("IAP2_MAPS_DISPLAY_NAME");
    if (env_name && env_name[0] != '\0') {
        snprintf(g_maps_display_name, sizeof(g_maps_display_name), "%s", env_name);
    }
    bus_set_sticky(EVT_DESTINATION, false);
    bus_set_policy(EVT_DESTINATION, BUS_POLICY_RELIABLE);
    LOG_INFO(LOG_MODULE, "Destination sharing %s (MapsDisplayName='%s')",
             g_dest_enabled ? "enabled" : "disabled", g_maps_display_name);
}

static void dest_shutdown(void) {
    pthread_mutex_lock(&g_dest_lock);
    g_dest_declared = false;
    g_dest_started = false;
    pthread_mutex_unlock(&g_dest_lock);
}

static size_t dest_on_identify(hook_context_t* ctx, uint8_t* buf, size_t len, size_t max_len) {
    if (!g_dest_enabled || !buf || len < 6) return len;

    bool ok = identify_lists_msg(buf, len, IDENT_LIST_SENT, IAP2_MSG_DEST_INFO_START) &&
              identify_lists_msg(buf, len, IDENT_LIST_SENT, IAP2_MSG_DEST_INFO_STOP) &&
              identify_lists_msg(buf, len, IDENT_LIST_SENT, IAP2_MSG_DEST_INFO_STATUS) &&
              identify_lists_msg(buf, len, IDENT_LIST_RECV, IAP2_MSG_DEST_INFO);

    pthread_mutex_lock(&g_dest_lock);
    g_dest_declared = ok;
    g_dest_started = false;
    pthread_mutex_unlock(&g_dest_lock);

    if (!ok) {
        LOG_WARN(LOG_MODULE,
                 "Identify missing 0x10DA/0x10DB/0x10DC/0x10DD (dio_manager.json not patched): destination sharing inactive");
        return len;
    }

    size_t needed = len;
    size_t new_len = dest_patch_identify_buf(buf, len, max_len, g_maps_display_name, &needed);
    if (new_len == len && needed > max_len) {
        size_t cap = 0;
        uint8_t* grown = hook_identify_grow(ctx, len, needed, &cap);
        if (!grown) {
            LOG_WARN(LOG_MODULE, "Identify resize failed for MapsDisplayName (need %zu > cap %zu)",
                     needed, max_len);
            return len;
        }
        buf = grown;
        new_len = dest_patch_identify_buf(buf, len, cap, g_maps_display_name, &needed);
    }

    if (new_len != len) {
        if (ctx && ctx->_priv) {
            *(unsigned int*)((char*)ctx->_priv + 4) = (unsigned int)new_len;
        }
        LOG_WARN(LOG_MODULE, "Identify: +MapsDisplayName='%s' (%zu -> %zu bytes)",
                 g_maps_display_name, len, new_len);
    }
    return new_len;
}

static void dest_send_start(const char* why) {
    (void)why;
    bool should_send = false;
    pthread_mutex_lock(&g_dest_lock);
    if (g_dest_enabled && g_dest_declared && !g_dest_started) {
        g_dest_started = true;
        should_send = true;
    }
    pthread_mutex_unlock(&g_dest_lock);
    if (!should_send) return;

    hook_result_t rc = hook_inject_message(IAP2_MSG_DEST_INFO_START, NULL, 0);
    if (rc == HOOK_OK) {
        LOG_WARN(LOG_MODULE, "Sent StartDestinationInformation (0x10DA) on %s", why);
    } else {
        pthread_mutex_lock(&g_dest_lock);
        g_dest_started = false;
        pthread_mutex_unlock(&g_dest_lock);
        LOG_WARN(LOG_MODULE, "Failed to send StartDestinationInformation (0x10DA) rc=%d", rc);
    }
}

#ifndef DEST_HOOK_TESTING
static void* dest_deferred_start_thread(void* arg) {
    uint32_t gen = (uint32_t)(uintptr_t)arg;
    /* Cinemo's ICinemoIAP::SendIAP2 rejects calls (rc=13) at auth_done + 0 ms
     * and during the first post-auth burst; wait 2 s like rgd_hook's 0x5200
     * retry while aborting immediately on disconnect/shutdown. */
    for (int i = 0; i < 20; i++) {
        usleep(100000);
        pthread_mutex_lock(&g_dest_lock);
        bool alive = (g_dest_gen == gen && g_dest_enabled && g_dest_declared && !g_dest_started);
        pthread_mutex_unlock(&g_dest_lock);
        if (!alive) return NULL;
    }
    dest_send_start("auth_done+2s");
    return NULL;
}
#endif

static void dest_schedule_start(void) {
    uint32_t gen;
    bool should_schedule = false;
    pthread_mutex_lock(&g_dest_lock);
    if (g_dest_enabled && g_dest_declared && !g_dest_started) {
        should_schedule = true;
        gen = g_dest_gen;
    }
    pthread_mutex_unlock(&g_dest_lock);
    if (!should_schedule) return;

#ifdef DEST_HOOK_TESTING
    (void)gen;
    dest_send_start("auth_done+2s");
#else
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, dest_deferred_start_thread, (void*)(uintptr_t)gen) != 0) {
        LOG_WARN(LOG_MODULE, "Failed to spawn deferred 0x10DA thread; sending immediately");
        dest_send_start("auth_done_fallback");
    }
    pthread_attr_destroy(&attr);
#endif
}

static void dest_send_stop(void) {
    bool was_started = false;
    pthread_mutex_lock(&g_dest_lock);
    was_started = g_dest_started;
    g_dest_started = false;
    g_dest_gen++;
    pthread_mutex_unlock(&g_dest_lock);
    if (was_started) {
        (void)hook_inject_message(IAP2_MSG_DEST_INFO_STOP, NULL, 0);
    }
}

static void dest_on_state(hook_context_t* ctx, int event, void* event_data) {
    (void)ctx;
    (void)event_data;
    switch (event) {
        case HOOK_EVENT_IDENTIFY_START:
            pthread_mutex_lock(&g_dest_lock);
            g_dest_started = false;
            g_dest_gen++;
            pthread_mutex_unlock(&g_dest_lock);
            break;
        case HOOK_EVENT_AUTH_DONE:
            dest_schedule_start();
            break;
        case HOOK_EVENT_RESYNC:
            pthread_mutex_lock(&g_dest_lock);
            g_dest_started = false;
            pthread_mutex_unlock(&g_dest_lock);
            dest_send_start("resync");
            break;
        case HOOK_EVENT_DISCONNECT:
            dest_send_stop();
            break;
        case HOOK_EVENT_SHUTDOWN:
            dest_shutdown();
            break;
        default:
            break;
    }
}

static void log_payload_hex_warn(const uint8_t* payload, size_t len) {
    /* Log up to 128 bytes at WARN so first car tests capture the exact iOS
     * 0x10DB TLV layout without requiring carplay_verbose. */
    size_t n = len > 128 ? 128 : len;
    char hex[128 * 3 + 1];
    size_t pos = 0;
    for (size_t i = 0; i < n && pos + 3 < sizeof(hex); i++) {
        pos += (size_t)snprintf(hex + pos, sizeof(hex) - pos, "%02X ", payload[i]);
    }
    hex[pos] = '\0';
    LOG_WARN(LOG_MODULE, "0x10DB raw (%zu B%s): %s",
             len, len > n ? ", truncated" : "", hex);
}

static void publish_destination_bus(const dest_info_t* info) {
    uint8_t buf[1024];
    bus_text_builder_t b;
    char lat_s[32], lon_s[32];

    snprintf(lat_s, sizeof(lat_s), "%.7f", info->latitude);
    snprintf(lon_s, sizeof(lon_s), "%.7f", info->longitude);

    bus_text_begin_with(&b, "destination", buf, sizeof(buf));
    if (info->has_uid)  bus_text_str(&b, "uid", info->uid);
    if (info->has_name) bus_text_str(&b, "name", info->name);
    bus_text_str(&b, "lat", lat_s);
    bus_text_str(&b, "lon", lon_s);

    hook_result_t rc = bus_send_text(EVT_DESTINATION, 0, &b);
    if (rc != HOOK_OK) {
        LOG_WARN(LOG_MODULE, "Failed to publish EVT_DESTINATION on bus rc=%d", rc);
    }
}

static bool dest_on_message(hook_context_t* ctx, const iap2_frame_t* frame) {
    if (!g_dest_enabled || !ctx || !frame) return false;
    if (ctx->direction != MSG_DIR_INCOMING || frame->msgid != IAP2_MSG_DEST_INFO) return false;

    log_payload_hex_warn(frame->payload, frame->payload_len);

    dest_info_t info;
    bool ok = dest_parse_info(frame->payload, frame->payload_len, &info);

    uint8_t status_payload[192];
    size_t status_len = dest_build_status(status_payload, sizeof(status_payload),
                                          info.has_uid ? info.uid : NULL, ok);
    if (status_len > 0) {
        hook_result_t rc = hook_inject_message(IAP2_MSG_DEST_INFO_STATUS, status_payload, status_len);
        (void)rc;
        LOG_WARN(LOG_MODULE, "Sent DestinationInformationStatus (0x10DD) ok=%d rc=%d",
                 ok ? 1 : 0, rc);
    }

    if (ok) {
        LOG_WARN(LOG_MODULE, "Destination received: name='%s' lat=%.6f lon=%.6f uid='%s'",
                 info.has_name ? info.name : "", info.latitude, info.longitude,
                 info.has_uid ? info.uid : "");
        publish_destination_bus(&info);
    } else {
        LOG_WARN(LOG_MODULE, "DestinationInformation (0x10DB) had no decodable coordinates");
    }

    return true;
}

const hook_module_def_t dest_module_def = {
    .name = "destination",
    .priority = HOOK_PRIORITY_NORMAL,
    .msg_filter = dest_msg_filter,
    .msg_filter_count = sizeof(dest_msg_filter) / sizeof(dest_msg_filter[0]),
    .on_message = dest_on_message,
    .on_identify = dest_on_identify,
    .on_state = dest_on_state,
    .on_init = dest_init,
    .on_shutdown = dest_shutdown,
};
