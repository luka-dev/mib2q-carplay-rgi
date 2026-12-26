/*
 * Destination Information Hook Module Implementation
 *
 * Protocol flow (Apple iAP2 Destination Information):
 *   1. dio_manager.json declares:
 *        MessagesSentByAccessory:    0x10DA, 0x10DC, 0x10DD
 *        MessagesReceivedFromDevice: 0x10DB
 *   2. IdentificationInformation (0x1D01) carries VehicleInformationComponent
 *      (TLV 20) with DisplayName (sub-TLV 6) and MapsDisplayName (sub-TLV 8,
 *      e.g. "Audi").  This module runs at HOOK_PRIORITY_LAST (after
 *      vehicle_hook at HOOK_PRIORITY_LOW) so vehicle_hook's EngineType
 *      (sub-TLV 2) is always preserved when splicing sub-TLV 8 into TLV 20.
 *   3. Once both IdentificationAccepted (HOOK_EVENT_IDENTIFY_OK) and
 *      AuthenticationSucceeded (HOOK_EVENT_AUTH_DONE) complete, a single
 *      joinable worker waits 2 s for Cinemo's post-auth burst to settle and
 *      sends StartDestinationInformation (0x10DA), retrying boundedly on
 *      HOOK_ERR_BUSY.  HOOK_EVENT_RESYNC (wireless BT -> Wi-Fi tunnel handoff)
 *      re-arms 0x10DA immediately.
 *   4. On incoming DestinationInformation (0x10DB):
 *        - Parse UniqueIdentifier, Name (or Address fallback), and
 *          CenterCoordinate / EntryPoint (Latitude, Longitude).
 *        - Reply immediately with DestinationInformationStatus (0x10DD) well
 *          inside Apple's 3-second deadline, reporting the coordinate TLV used.
 *        - Publish EVT_DESTINATION (non-sticky text) on CarplayBus so Java's
 *          DestinationSharingModule hands it to Audi NaviADBService.
 *   5. On disconnect (not process teardown), send StopDestinationInformation
 *      (0x10DC) if started.
 *
 * Environment overrides (optional):
 *   IAP2_DESTINATION_SHARING=0   disable the module completely
 *   IAP2_MAPS_DISPLAY_NAME=...   override MapsDisplayName (default "Audi")
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */

#include "dest_hook.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

DEFINE_LOG_MODULE(DEST);

/* Identify TLVs */
#define IDENT_LIST_SENT                 6
#define IDENT_LIST_RECV                 7
#define IDENT_VEHICLE_INFORMATION       20
#define VEH_INFO_SUB_COMP_ID            0
#define VEH_INFO_SUB_NAME               1
#define VEH_INFO_SUB_DISPLAY_NAME       6
#define VEH_INFO_SUB_MAPS_DISPLAY_NAME  8
#define DEST_VEH_INFO_COMP_ID           0x0F20

/* DestinationInformation (0x10DB) top-level TLVs */
#define DEST_TLV_UNIQUE_ID              0x0000
#define DEST_TLV_DISPLAY_NAME           0x0001
/* DEST_TLV_CENTER_COORD (0x0002) and DEST_TLV_ENTRY_POINT (0x0004) in dest_hook.h */
#define DEST_TLV_ADDRESS                0x0003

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

#define DEST_DEFER_START_MS             2000
#define DEST_RETRY_DELAY_MS             500
#define DEST_START_MAX_ATTEMPTS         5
#define DEST_SHUTDOWN_WAIT_MS           1000

static const uint16_t dest_msg_filter[] = {
    IAP2_MSG_DEST_INFO,
};

static pthread_mutex_t g_dest_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_dest_cond;
static pthread_once_t  g_dest_cond_once = PTHREAD_ONCE_INIT;
static clockid_t       g_dest_cond_clock = CLOCK_REALTIME;

static bool      g_dest_enabled = true;
static bool      g_dest_declared = false;
static bool      g_dest_identify_ok = false;
static bool      g_dest_auth_done = false;
static bool      g_dest_started = false;
static bool      g_dest_start_pending = false;
static bool      g_dest_start_immediate = false;
static bool      g_dest_shutdown = false;
static bool      g_worker_started = false;
static bool      g_worker_exited = true;
static pthread_t g_worker_thread;
static uint32_t  g_dest_gen = 1;
static char      g_vehicle_display_name[64] = "Audi";
static char      g_maps_display_name[64] = "Audi";

static void init_cond_once(void) {
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr) == 0) {
        if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0 &&
            pthread_cond_init(&g_dest_cond, &attr) == 0) {
            g_dest_cond_clock = CLOCK_MONOTONIC;
            pthread_condattr_destroy(&attr);
            return;
        }
        pthread_condattr_destroy(&attr);
    }
    g_dest_cond_clock = CLOCK_REALTIME;
    pthread_cond_init(&g_dest_cond, NULL);
}

static void ensure_cond_init(void) {
    pthread_once(&g_dest_cond_once, init_cond_once);
}

static void deadline_after_ms(struct timespec* ts, int ms) {
    ensure_cond_init();
    clock_gettime(g_dest_cond_clock, ts);
    ts->tv_sec += ms / 1000;
    ts->tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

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

/* UTF-8 safe copy that strips CR/LF and control characters so multiline
 * destination names cannot inject extra CarplayBus key:type:value lines or
 * split a multi-byte UTF-8 sequence at the destination buffer boundary. */
static void copy_tlv_str(const iap2_tlv_t* t, char* dst, size_t cap) {
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!t || !t->value || t->value_len == 0) return;

    size_t raw_len = t->value_len;
    while (raw_len > 0 && t->value[raw_len - 1] == '\0') raw_len--;

    size_t j = 0;
    size_t i = 0;
    for (; i < raw_len && j + 1 < cap; i++) {
        uint8_t c = t->value[i];
        if (c == '\r' || c == '\n') {
            if (j > 0 && dst[j - 1] != ' ') dst[j++] = ' ';
        } else if (c < 0x20 || c == 0x7F) {
            continue;
        } else {
            dst[j++] = (char)c;
        }
    }

    /* Back up off any incomplete multi-byte UTF-8 sequence when truncated. */
    if (i < raw_len && j > 0) {
        size_t trim = j;
        while (trim > 0 && (((uint8_t)dst[trim - 1] & 0xC0) == 0x80)) {
            trim--;
        }
        if (trim > 0) {
            uint8_t lead = (uint8_t)dst[trim - 1];
            size_t seq_len = 1;
            if ((lead & 0xE0) == 0xC0) seq_len = 2;
            else if ((lead & 0xF0) == 0xE0) seq_len = 3;
            else if ((lead & 0xF8) == 0xF0) seq_len = 4;
            if (seq_len > 1 && (j - (trim - 1)) < seq_len) {
                j = trim - 1;
            }
        } else {
            j = 0;
        }
    }
    while (j > 0 && dst[j - 1] == ' ') j--;
    dst[j] = '\0';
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
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!payload) return false;

    iap2_tlv_t t;
    size_t off = 0;
    bool have_center = false;
    bool have_entry = false;
    double entry_lat = 0.0, entry_lon = 0.0;
    char addr_fallback[DEST_NAME_MAX];
    addr_fallback[0] = '\0';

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
            case DEST_TLV_ADDRESS:
                copy_tlv_str(&t, addr_fallback, sizeof(addr_fallback));
                break;
            case DEST_TLV_CENTER_COORD:
                if (parse_coord_group(t.value, t.value_len, &out->latitude, &out->longitude)) {
                    have_center = true;
                    out->coord_tlv_id = DEST_TLV_CENTER_COORD;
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

    if (!out->has_name && addr_fallback[0] != '\0') {
        snprintf(out->name, sizeof(out->name), "%s", addr_fallback);
        out->has_name = true;
    }

    if (!have_center && have_entry) {
        out->latitude = entry_lat;
        out->longitude = entry_lon;
        out->coord_tlv_id = DEST_TLV_ENTRY_POINT;
        have_center = true;
    }
    out->has_coords = have_center;
    return out->has_coords;
}

size_t dest_build_status(uint8_t* out, size_t out_max, const char* uid,
                         bool success, uint16_t used_param_id) {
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
         * sub-TLV 0x0002 (CenterCoordinate) or 0x0004 (EntryPoint).
         * Do NOT emit 0x0001 (FailureOccurred). */
        uint16_t param_id = (used_param_id == DEST_TLV_ENTRY_POINT)
            ? DEST_TLV_ENTRY_POINT : DEST_TLV_CENTER_COORD;
        uint8_t sub[4];
        size_t sub_len = iap2_build_tlv(sub, sizeof(sub), param_id, NULL, 0);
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

size_t dest_patch_identify_buf_names(uint8_t* buf, size_t len, size_t max_len,
                                     const char* vehicle_display_name,
                                     const char* maps_display_name, size_t* needed) {
    if (needed) *needed = len;
    if (!buf || len < 6 || !maps_display_name || !maps_display_name[0]) return len;
    const char* disp_name = (vehicle_display_name && vehicle_display_name[0])
        ? vehicle_display_name : maps_display_name;

    uint16_t info_len = 0;
    size_t info_rel = iap2_find_tlv_offset(buf + 6, len - 6, IDENT_VEHICLE_INFORMATION, &info_len);

    if (info_len >= 4) {
        size_t info_off = 6 + info_rel;
        iap2_tlv_t sub;
        bool has_display = iap2_find_tlv(buf + info_off + 4, (size_t)info_len - 4,
                                         VEH_INFO_SUB_DISPLAY_NAME, &sub);
        bool has_maps = iap2_find_tlv(buf + info_off + 4, (size_t)info_len - 4,
                                      VEH_INFO_SUB_MAPS_DISPLAY_NAME, &sub);
        if (has_display && has_maps) {
            return len; /* Both DisplayName (6) and MapsDisplayName (8) already present */
        }

        uint8_t add_sub[160];
        size_t add_len = 0;
        if (!has_display) {
            size_t w = iap2_build_tlv_str(add_sub + add_len, sizeof(add_sub) - add_len,
                                          VEH_INFO_SUB_DISPLAY_NAME, disp_name);
            if (w == 0) return len;
            add_len += w;
        }
        if (!has_maps) {
            size_t w = iap2_build_tlv_str(add_sub + add_len, sizeof(add_sub) - add_len,
                                          VEH_INFO_SUB_MAPS_DISPLAY_NAME, maps_display_name);
            if (w == 0) return len;
            add_len += w;
        }

        size_t new_len = len + add_len;
        if (needed) *needed = new_len;
        if (new_len > max_len || new_len > 0xFFFFu || (size_t)info_len + add_len > 0xFFFFu) {
            return len;
        }

        size_t insert_at = info_off + info_len;
        size_t tail_len = len - insert_at;
        if (tail_len > 0) memmove(buf + insert_at + add_len, buf + insert_at, tail_len);
        memcpy(buf + insert_at, add_sub, add_len);
        write_be16(buf + info_off, (uint16_t)(info_len + add_len));
        write_be16(buf + 2, (uint16_t)new_len);
        return new_len;
    }

    /* No VehicleInformationComponent yet: append one with DisplayName (6) and
     * MapsDisplayName (8).  Because this module runs at HOOK_PRIORITY_LAST,
     * vehicle_hook (HOOK_PRIORITY_LOW) has already run first if enabled. */
    uint8_t body[192];
    size_t boff = 0, w;
    w = iap2_build_tlv_u16(body + boff, sizeof(body) - boff, VEH_INFO_SUB_COMP_ID, DEST_VEH_INFO_COMP_ID);
    if (!w) return len;
    boff += w;
    w = iap2_build_tlv_str(body + boff, sizeof(body) - boff, VEH_INFO_SUB_NAME, "Vehicle");
    if (!w) return len;
    boff += w;
    w = iap2_build_tlv_str(body + boff, sizeof(body) - boff, VEH_INFO_SUB_DISPLAY_NAME, disp_name);
    if (!w) return len;
    boff += w;
    w = iap2_build_tlv_str(body + boff, sizeof(body) - boff, VEH_INFO_SUB_MAPS_DISPLAY_NAME, maps_display_name);
    if (!w) return len;
    boff += w;

    uint8_t comp[204];
    size_t comp_len = iap2_build_tlv(comp, sizeof(comp), IDENT_VEHICLE_INFORMATION, body, boff);
    if (!comp_len) return len;

    size_t new_len = len + comp_len;
    if (needed) *needed = new_len;
    if (new_len > max_len || new_len > 0xFFFFu) return len;

    memcpy(buf + len, comp, comp_len);
    write_be16(buf + 2, (uint16_t)new_len);
    return new_len;
}

size_t dest_patch_identify_buf(uint8_t* buf, size_t len, size_t max_len,
                               const char* maps_display_name, size_t* needed) {
    return dest_patch_identify_buf_names(buf, len, max_len,
                                         maps_display_name, maps_display_name, needed);
}

/* ---------------- deferred start worker ---------------- */

static bool dest_try_send_start_for_gen(uint32_t gen, const char* why, hook_result_t* rc_out) {
    (void)why;
    bool should_send = false;
    pthread_mutex_lock(&g_dest_lock);
    if (!g_dest_shutdown && g_dest_enabled && g_dest_declared &&
        !g_dest_started && g_dest_gen == gen) {
        should_send = true;
    }
    pthread_mutex_unlock(&g_dest_lock);
    if (!should_send) {
        if (rc_out) *rc_out = HOOK_OK;
        return true;
    }

    hook_result_t rc = hook_inject_message(IAP2_MSG_DEST_INFO_START, NULL, 0);
    if (rc_out) *rc_out = rc;
    if (rc == HOOK_OK) {
        pthread_mutex_lock(&g_dest_lock);
        if (g_dest_gen == gen) {
            g_dest_started = true;
            g_dest_start_pending = false;
        }
        pthread_mutex_unlock(&g_dest_lock);
        LOG_INFO(LOG_MODULE, "Sent StartDestinationInformation (0x10DA) on %s", why);
        return true;
    }
    LOG_WARN(LOG_MODULE, "StartDestinationInformation (0x10DA) failed on %s rc=%d", why, rc);
    return false;
}

#ifndef DEST_HOOK_TESTING
static void* dest_worker_main(void* arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_dest_lock);
        while (!g_dest_shutdown && !g_dest_start_pending) {
            pthread_cond_wait(&g_dest_cond, &g_dest_lock);
        }
        if (g_dest_shutdown) {
            g_worker_exited = true;
            pthread_cond_broadcast(&g_dest_cond);
            pthread_mutex_unlock(&g_dest_lock);
            return NULL;
        }

        uint32_t gen = g_dest_gen;
        bool immediate = g_dest_start_immediate;
        g_dest_start_pending = false;
        g_dest_start_immediate = false;

        /* Cinemo's ICinemoIAP::SendIAP2 rejects calls (rc=13) at auth_done + 0 ms
         * while the post-auth burst is still settling; wait 2 s interruptibly. */
        if (!immediate) {
            struct timespec dl;
            deadline_after_ms(&dl, DEST_DEFER_START_MS);
            while (!g_dest_shutdown && g_dest_gen == gen && !g_dest_start_pending) {
                if (pthread_cond_timedwait(&g_dest_cond, &g_dest_lock, &dl) == ETIMEDOUT) break;
            }
            if (g_dest_shutdown || g_dest_gen != gen || g_dest_start_pending) {
                pthread_mutex_unlock(&g_dest_lock);
                continue;
            }
        }
        pthread_mutex_unlock(&g_dest_lock);

        for (int attempt = 0; attempt < DEST_START_MAX_ATTEMPTS; attempt++) {
            hook_result_t rc = HOOK_OK;
            if (dest_try_send_start_for_gen(gen, immediate ? "resync_retry" : "auth_identify+2s", &rc)) {
                break;
            }
            if (attempt + 1 >= DEST_START_MAX_ATTEMPTS) break;

            struct timespec dl;
            deadline_after_ms(&dl, DEST_RETRY_DELAY_MS);
            pthread_mutex_lock(&g_dest_lock);
            while (!g_dest_shutdown && g_dest_gen == gen && !g_dest_start_pending) {
                if (pthread_cond_timedwait(&g_dest_cond, &g_dest_lock, &dl) == ETIMEDOUT) break;
            }
            bool aborted = (g_dest_shutdown || g_dest_gen != gen || g_dest_start_pending);
            pthread_mutex_unlock(&g_dest_lock);
            if (aborted) break;
        }
    }
}

static void ensure_worker_locked(void) {
    ensure_cond_init();
    if (g_worker_started || g_dest_shutdown) return;
    g_worker_exited = false;
    if (pthread_create(&g_worker_thread, NULL, dest_worker_main, NULL) == 0) {
        g_worker_started = true;
    } else {
        g_worker_exited = true;
        LOG_WARN(LOG_MODULE, "Failed to spawn deferred 0x10DA worker thread");
    }
}
#endif

static void dest_schedule_start(bool immediate) {
    ensure_cond_init();
    uint32_t gen = 0;
    bool should_schedule = false;

    pthread_mutex_lock(&g_dest_lock);
    if (!g_dest_shutdown && g_dest_enabled && g_dest_declared &&
        g_dest_identify_ok && g_dest_auth_done && !g_dest_started) {
        should_schedule = true;
        gen = g_dest_gen;
#ifndef DEST_HOOK_TESTING
        g_dest_start_pending = true;
        g_dest_start_immediate = immediate;
        ensure_worker_locked();
        bool worker_ok = g_worker_started;
        pthread_cond_broadcast(&g_dest_cond);
        pthread_mutex_unlock(&g_dest_lock);
        if (!worker_ok) {
            (void)dest_try_send_start_for_gen(gen, "fallback_inline", NULL);
        }
        return;
#endif
    }
    pthread_mutex_unlock(&g_dest_lock);
    if (!should_schedule) return;

#ifdef DEST_HOOK_TESTING
    for (int attempt = 0; attempt < DEST_START_MAX_ATTEMPTS; attempt++) {
        hook_result_t rc = HOOK_OK;
        if (dest_try_send_start_for_gen(gen, immediate ? "resync" : "auth_identify", &rc)) {
            break;
        }
    }
#endif
}

static void dest_send_stop(void) {
    bool was_started = false;
    ensure_cond_init();
    pthread_mutex_lock(&g_dest_lock);
    was_started = g_dest_started;
    g_dest_started = false;
    g_dest_start_pending = false;
    g_dest_identify_ok = false;
    g_dest_auth_done = false;
    g_dest_gen++;
    pthread_cond_broadcast(&g_dest_cond);
    pthread_mutex_unlock(&g_dest_lock);
    if (was_started) {
        (void)hook_inject_message(IAP2_MSG_DEST_INFO_STOP, NULL, 0);
    }
}

/* ---------------- module callbacks ---------------- */

static void dest_init(void) {
    ensure_cond_init();
    pthread_mutex_lock(&g_dest_lock);
    g_dest_shutdown = false;
    g_dest_enabled = true;
    g_dest_declared = false;
    g_dest_identify_ok = false;
    g_dest_auth_done = false;
    g_dest_started = false;
    g_dest_start_pending = false;
    g_dest_start_immediate = false;
    snprintf(g_vehicle_display_name, sizeof(g_vehicle_display_name), "%s", "Audi");
    snprintf(g_maps_display_name, sizeof(g_maps_display_name), "%s", "Audi");

    const char* env_en = getenv("IAP2_DESTINATION_SHARING");
    if (env_en && (strcmp(env_en, "0") == 0 || strcmp(env_en, "no") == 0 ||
                   strcmp(env_en, "false") == 0 || strcmp(env_en, "off") == 0)) {
        g_dest_enabled = false;
    }
    const char* env_veh = getenv("CP_VEHICLE_DISPLAY_NAME");
    if (env_veh && env_veh[0] != '\0') {
        iap2_tlv_t veh_tlv = {
            .id = 0,
            .len = 0,
            .value = (const uint8_t*)env_veh,
            .value_len = strlen(env_veh)
        };
        copy_tlv_str(&veh_tlv, g_vehicle_display_name, sizeof(g_vehicle_display_name));
        if (g_vehicle_display_name[0] == '\0') {
            snprintf(g_vehicle_display_name, sizeof(g_vehicle_display_name), "%s", "Audi");
        }
    }
    snprintf(g_maps_display_name, sizeof(g_maps_display_name), "%s", g_vehicle_display_name);
    const char* env_name = getenv("IAP2_MAPS_DISPLAY_NAME");
    if (env_name && env_name[0] != '\0') {
        iap2_tlv_t name_tlv = {
            .id = 0,
            .len = 0,
            .value = (const uint8_t*)env_name,
            .value_len = strlen(env_name)
        };
        copy_tlv_str(&name_tlv, g_maps_display_name, sizeof(g_maps_display_name));
        if (g_maps_display_name[0] == '\0') {
            snprintf(g_maps_display_name, sizeof(g_maps_display_name), "%s", g_vehicle_display_name);
        }
    }
    pthread_mutex_unlock(&g_dest_lock);

    bus_set_sticky(EVT_DESTINATION, false);
    bus_set_policy(EVT_DESTINATION, BUS_POLICY_RELIABLE);
    LOG_INFO(LOG_MODULE, "Destination sharing %s (DisplayName='%s', MapsDisplayName='%s')",
             g_dest_enabled ? "enabled" : "disabled", g_vehicle_display_name, g_maps_display_name);
}

static void dest_shutdown(void) {
    pthread_t join_tid;
    bool do_join = false;

    ensure_cond_init();
    pthread_mutex_lock(&g_dest_lock);
    g_dest_shutdown = true;
    g_dest_declared = false;
    g_dest_identify_ok = false;
    g_dest_auth_done = false;
    g_dest_started = false;
    g_dest_start_pending = false;
    g_dest_gen++;
    pthread_cond_broadcast(&g_dest_cond);
    if (g_worker_started) {
        struct timespec dl;
        deadline_after_ms(&dl, DEST_SHUTDOWN_WAIT_MS);
        while (!g_worker_exited) {
            if (pthread_cond_timedwait(&g_dest_cond, &g_dest_lock, &dl) == ETIMEDOUT) break;
        }
        if (g_worker_exited) {
            join_tid = g_worker_thread;
            g_worker_started = false;
            do_join = true;
        }
    }
    pthread_mutex_unlock(&g_dest_lock);

    if (do_join) pthread_join(join_tid, NULL);
}

static size_t dest_on_identify(hook_context_t* ctx, uint8_t* buf, size_t len, size_t max_len) {
    char vehicle_name[64];
    char maps_name[64];
    pthread_mutex_lock(&g_dest_lock);
    bool enabled = g_dest_enabled && !g_dest_shutdown;
    snprintf(vehicle_name, sizeof(vehicle_name), "%s", g_vehicle_display_name);
    snprintf(maps_name, sizeof(maps_name), "%s", g_maps_display_name);
    pthread_mutex_unlock(&g_dest_lock);

    if (!enabled || !buf || len < 6) return len;

    bool ok = identify_lists_msg(buf, len, IDENT_LIST_SENT, IAP2_MSG_DEST_INFO_START) &&
              identify_lists_msg(buf, len, IDENT_LIST_SENT, IAP2_MSG_DEST_INFO_STOP) &&
              identify_lists_msg(buf, len, IDENT_LIST_SENT, IAP2_MSG_DEST_INFO_STATUS) &&
              identify_lists_msg(buf, len, IDENT_LIST_RECV, IAP2_MSG_DEST_INFO);

    pthread_mutex_lock(&g_dest_lock);
    g_dest_declared = ok;
    g_dest_started = false;
    g_dest_start_pending = false;
    pthread_mutex_unlock(&g_dest_lock);

    if (!ok) {
        if (cp_dio_owner_is_wireless()) {
            LOG_INFO(LOG_MODULE,
                     "Wireless Identify omits 0x10DA..0x10DD; destination sharing deferred to Wi-Fi tunnel");
        } else {
            LOG_WARN(LOG_MODULE,
                     "Identify missing 0x10DA/0x10DB/0x10DC/0x10DD (dio_manager.json not patched): destination sharing inactive");
        }
        return len;
    }

    size_t needed = len;
    size_t new_len = dest_patch_identify_buf_names(buf, len, max_len, vehicle_name, maps_name, &needed);
    if (new_len == len && needed > max_len) {
        size_t cap = 0;
        uint8_t* grown = hook_identify_grow(ctx, len, needed, &cap);
        if (!grown) {
            LOG_WARN(LOG_MODULE, "Identify resize failed for MapsDisplayName (need %zu > cap %zu)",
                     needed, max_len);
            return len;
        }
        buf = grown;
        new_len = dest_patch_identify_buf_names(buf, len, cap, vehicle_name, maps_name, &needed);
    }

    if (new_len != len) {
        if (ctx && ctx->_priv) {
            *(unsigned int*)((char*)ctx->_priv + 4) = (unsigned int)new_len;
        }
        LOG_INFO(LOG_MODULE, "Identify: +DisplayName='%s' +MapsDisplayName='%s' (%zu -> %zu bytes)",
                 vehicle_name, maps_name, len, new_len);
    }
    return new_len;
}

static void dest_on_state(hook_context_t* ctx, int event, void* event_data) {
    (void)event_data;
    switch (event) {
        case HOOK_EVENT_IDENTIFY_START:
            ensure_cond_init();
            pthread_mutex_lock(&g_dest_lock);
            g_dest_identify_ok = false;
            g_dest_auth_done = false;
            g_dest_started = false;
            g_dest_start_pending = false;
            g_dest_gen++;
            pthread_cond_broadcast(&g_dest_cond);
            pthread_mutex_unlock(&g_dest_lock);
            break;
        case HOOK_EVENT_IDENTIFY_OK:
            pthread_mutex_lock(&g_dest_lock);
            g_dest_identify_ok = true;
            if (ctx && ctx->auth_done) g_dest_auth_done = true;
            pthread_mutex_unlock(&g_dest_lock);
            dest_schedule_start(false);
            break;
        case HOOK_EVENT_AUTH_DONE:
            pthread_mutex_lock(&g_dest_lock);
            g_dest_auth_done = true;
            if (ctx && ctx->identify_accepted) g_dest_identify_ok = true;
            pthread_mutex_unlock(&g_dest_lock);
            dest_schedule_start(false);
            break;
        case HOOK_EVENT_RESYNC: {
            uint32_t gen;
            ensure_cond_init();
            pthread_mutex_lock(&g_dest_lock);
            g_dest_identify_ok = true;
            g_dest_auth_done = true;
            g_dest_started = false;
            g_dest_start_pending = false;
            gen = ++g_dest_gen;
            pthread_cond_broadcast(&g_dest_cond);
            pthread_mutex_unlock(&g_dest_lock);
            if (!dest_try_send_start_for_gen(gen, "resync", NULL)) {
                dest_schedule_start(true);
            }
            break;
        }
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

static bool publish_destination_bus(const dest_info_t* info) {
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
        return false;
    }
    return true;
}

static bool dest_on_message(hook_context_t* ctx, const iap2_frame_t* frame) {
    pthread_mutex_lock(&g_dest_lock);
    bool enabled = g_dest_enabled && !g_dest_shutdown;
    pthread_mutex_unlock(&g_dest_lock);

    if (!enabled || !ctx || !frame) return false;
    if (ctx->direction != MSG_DIR_INCOMING || frame->msgid != IAP2_MSG_DEST_INFO) return false;

    LOG_HEXDUMP(LOG_MODULE, "0x10DB raw", frame->payload, frame->payload_len);

    dest_info_t info;
    memset(&info, 0, sizeof(info));
    bool ok = dest_parse_info(frame->payload, frame->payload_len, &info);
    bool published = ok ? publish_destination_bus(&info) : false;
    bool status_ok = ok && published;

    uint8_t status_payload[192];
    size_t status_len = dest_build_status(status_payload, sizeof(status_payload),
                                          info.has_uid ? info.uid : NULL,
                                          status_ok, info.coord_tlv_id);
    hook_result_t rc = HOOK_OK;
    if (status_len > 0) {
        rc = hook_inject_message(IAP2_MSG_DEST_INFO_STATUS, status_payload, status_len);
        if (rc != HOOK_OK) {
            LOG_WARN(LOG_MODULE, "Failed to send DestinationInformationStatus (0x10DD) ok=%d rc=%d",
                     status_ok ? 1 : 0, rc);
        }
    }

    if (status_ok) {
        LOG_INFO(LOG_MODULE, "DestinationInformation (0x10DB) accepted (coord_tlv=0x%04X status_rc=%d)",
                 (unsigned)info.coord_tlv_id, rc);
        LOG_DEBUG(LOG_MODULE, "Destination details: name='%s' lat=%.6f lon=%.6f uid='%s'",
                  info.has_name ? info.name : "", info.latitude, info.longitude,
                  info.has_uid ? info.uid : "");
    } else if (ok) {
        LOG_WARN(LOG_MODULE, "DestinationInformation (0x10DB) dropped: bus handoff failed (status_rc=%d)",
                 rc);
    } else {
        LOG_WARN(LOG_MODULE, "DestinationInformation (0x10DB) had no decodable coordinates (len=%zu)",
                 frame->payload_len);
    }

    return true;
}

const hook_module_def_t dest_module_def = {
    .name = "destination",
    .priority = HOOK_PRIORITY_LAST,
    .msg_filter = dest_msg_filter,
    .msg_filter_count = sizeof(dest_msg_filter) / sizeof(dest_msg_filter[0]),
    .on_message = dest_on_message,
    .on_identify = dest_on_identify,
    .on_state = dest_on_state,
    .on_init = dest_init,
    .on_shutdown = dest_shutdown,
};
