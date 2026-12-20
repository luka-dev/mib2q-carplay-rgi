/*
 * CarPlay AppLinks Hook Module
 *
 * Implements iAP2 AppLinks discovery (0xAD00..0xAD02) and on-demand icon
 * caching (0xAD03..0xAD04 + FileTransfer setup_type=8) across both wired
 * Cinemo NmeIAP2 and wireless iAPChannel / BT RFCOMM sessions.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
#define _POSIX_C_SOURCE 200809L

#include "applinks_hook.h"
#include "../coverart/coverart_hook.h"
#include "../coverart/coverart_stream.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

DEFINE_LOG_MODULE(APPLINKS);

#define IDENT_PARAM_SENT_BY_ACC   6
#define IDENT_PARAM_RECV_FROM_ACC 7

#define ICON_QUEUE_CAP            APPLINKS_MAX_APPS
#define SAVE_QUEUE_CAP            16
#define ICON_WAIT_TIMEOUT_MS      2000
#define ICON_DRAIN_WAIT_MS        1500
#define START_RETRY_DELAY_MS      250
#define START_RETRY_MAX           5
#define FT_MAP_SLOTS              16

/* Keep each EVT_APPLINKS_CATALOG frame well under BUS_TEXT_BUILDER_LARGE_CAP (64 KiB). */
#define BUS_CATALOG_CHUNK_SOFT_CAP 52000u

/* Bounded persistent icon cache on /mnt/persist (evict oldest by mtime). */
#define APPLINKS_MAX_CACHE_BYTES  (16u * 1024u * 1024u)
#define APPLINKS_MAX_CACHE_FILES  256u

typedef struct {
    char     bundle[APPLINKS_MAX_BUNDLE];
    uint8_t  hash[APPLINKS_MAX_HASH];
    uint8_t  hash_len;
} icon_req_t;

typedef struct {
    char     base_dir[256];
    char     bundle[APPLINKS_MAX_BUNDLE];
    uint8_t  hash[APPLINKS_MAX_HASH];
    uint8_t  hash_len;
    uint32_t gen;
    uint8_t* data;
    size_t   len;
} icon_save_job_t;

typedef struct {
    bool     valid;
    uint8_t  ft_id;
    uint32_t gen;
    char     bundle[APPLINKS_MAX_BUNDLE];
    uint8_t  hash[APPLINKS_MAX_HASH];
    uint8_t  hash_len;
} ft_binding_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cond;
static pthread_once_t  g_cond_once = PTHREAD_ONCE_INIT;
static clockid_t       g_cond_clock = CLOCK_REALTIME;

static bool                 g_identified_links = false;
static bool                 g_identified_icons = false;
static bool                 g_start_sent = false;
static bool                 g_retry_start = false;
static uint32_t             g_retry_start_gen = 0;
static int                  g_retry_start_left = 0;
static bool                 g_runtime_active = false;
static bool                 g_worker_started = false;
static bool                 g_worker_shutdown = false;
static bool                 g_worker_exited = true;
static pthread_t            g_worker_thread;
static uint32_t             g_session_gen = 1;
static uint32_t             g_catalog_pub_gen = 0;

static applinks_catalog_t   g_catalog;
static bool                 g_pending_cat_dirty = false;
static bool                 g_pending_cat_enqueue_icons = false;
static uint32_t             g_pending_cat_gen = 0;
static applinks_catalog_t   g_pending_cat;
static applinks_catalog_t   g_worker_snap; /* used exclusively by single icon_worker_main thread */

static icon_req_t           g_icon_q[ICON_QUEUE_CAP];
static size_t               g_q_head = 0;
static size_t               g_q_count = 0;

static icon_save_job_t      g_save_q[SAVE_QUEUE_CAP];
static size_t               g_save_head = 0;
static size_t               g_save_count = 0;

static bool                 g_inflight = false;
static char                 g_inflight_bundle[APPLINKS_MAX_BUNDLE];
static bool                 g_inflight_has_ft_id = false;
static uint8_t              g_inflight_ft_id = 0;
static bool                 g_inflight_done = false;
static uint32_t             g_inflight_gen = 0;

static ft_binding_t         g_ft_map[FT_MAP_SLOTS];
static size_t               g_ft_next = 0;

static bool                 g_purge_tmp_dirty = false;
static char                 g_cache_dir[256] = APPLINKS_TMP_DEFAULT;
static char                 g_persist_dir[256] = APPLINKS_PERSIST_DEFAULT;

static const uint16_t applinks_msg_filter[] = {
    IAP2_MSG_APPLINKS_UPDATE,
    IAP2_MSG_APPLINKS_APP_ICON,
    IAP2_MSG_NOW_PLAYING_START
};

/* ---------- Condvar / Clock initialization ---------- */

static void init_cond_once(void) {
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr) == 0) {
        if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0 &&
            pthread_cond_init(&g_cond, &attr) == 0) {
            g_cond_clock = CLOCK_MONOTONIC;
            pthread_condattr_destroy(&attr);
            return;
        }
        pthread_condattr_destroy(&attr);
    }
    g_cond_clock = CLOCK_REALTIME;
    pthread_cond_init(&g_cond, NULL);
}

static void ensure_cond_init(void) {
    pthread_once(&g_cond_once, init_cond_once);
}

static void deadline_after_ms(struct timespec* ts, int ms) {
    ensure_cond_init();
    clock_gettime(g_cond_clock, ts);
    ts->tv_sec += ms / 1000;
    ts->tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

/* ---------- Small utilities ---------- */

void applinks_set_cache_dir(const char* dir) {
    pthread_mutex_lock(&g_lock);
    if (dir && *dir) {
        snprintf(g_cache_dir, sizeof(g_cache_dir), "%s", dir);
    } else {
        snprintf(g_cache_dir, sizeof(g_cache_dir), "%s", APPLINKS_TMP_DEFAULT);
    }
    pthread_mutex_unlock(&g_lock);
}

void applinks_set_persist_dir(const char* dir) {
    pthread_mutex_lock(&g_lock);
    if (dir && *dir) {
        snprintf(g_persist_dir, sizeof(g_persist_dir), "%s", dir);
    } else {
        snprintf(g_persist_dir, sizeof(g_persist_dir), "%s", APPLINKS_PERSIST_DEFAULT);
    }
    pthread_mutex_unlock(&g_lock);
}

static bool valid_bundle_char(unsigned char c) {
    return (c >= 'a' && c <= 'z') ||
           (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') ||
           c == '.' || c == '-' || c == '_';
}

bool applinks_sanitize_bundle(const char* raw, size_t raw_len, char* out, size_t cap) {
    if (!raw || !out || cap < 2 || raw_len == 0) return false;
    while (raw_len > 0 && raw[raw_len - 1] == '\0') raw_len--;
    if (raw_len == 0 || raw_len >= cap) return false;
    /* Reject "." / ".." / leading dot hidden filenames. */
    if (raw[0] == '.') return false;
    for (size_t i = 0; i < raw_len; i++) {
        if (!valid_bundle_char((unsigned char)raw[i])) return false;
    }
    for (size_t i = 0; i + 1 < raw_len; i++) {
        if (raw[i] == '.' && raw[i + 1] == '.') return false;
    }
    memcpy(out, raw, raw_len);
    out[raw_len] = '\0';
    return true;
}

static void copy_clean_text(const uint8_t* raw, size_t raw_len, char* out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!raw || raw_len == 0) return;
    while (raw_len > 0 && raw[raw_len - 1] == '\0') raw_len--;
    size_t j = 0;
    size_t i = 0;
    for (; i < raw_len && j + 1 < cap; i++) {
        unsigned char c = raw[i];
        if (c == '\r' || c == '\n') c = ' ';
        else if (c < 0x20 || c == 0x7F) continue;
        out[j++] = (char)c;
    }
    /* Back up off any partial multi-byte UTF-8 sequence at the truncation boundary. */
    if (i < raw_len && j > 0) {
        size_t trim = j;
        while (trim > 0 && (((uint8_t)out[trim - 1] & 0xC0) == 0x80)) {
            trim--;
        }
        if (trim > 0) {
            uint8_t lead = (uint8_t)out[trim - 1];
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
    out[j] = '\0';
}

void applinks_hash_to_hex(const uint8_t* hash, size_t len, char* out, size_t out_cap) {
    static const char hex[] = "0123456789abcdef";
    if (!out || out_cap == 0) return;
    size_t i;
    for (i = 0; i < len && (i * 2 + 2) < out_cap; i++) {
        out[i * 2]     = hex[(hash[i] >> 4) & 0x0F];
        out[i * 2 + 1] = hex[hash[i] & 0x0F];
    }
    out[i * 2] = '\0';
}

static int mkdir_p(const char* path) {
    char tmp[320];
    size_t len;
    if (!path || !*path) return -1;
    len = strlen(path);
    if (len >= sizeof(tmp)) return -1;
    memcpy(tmp, path, len + 1);
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
    return 0;
}

/* flat == true:  <base_dir>/carplay_icon_<bundle>.<ext> (no subdirs; QNX /tmp is flat /dev/shmem)
 * flat == false: <base_dir>/icons/<bundle>.<ext>        (persistent /mnt/persist/carplay/applinks) */
static bool icon_paths_for(const char* base_dir, bool flat, const char* bundle, const char* ext,
                           char* img_path, size_t img_cap,
                           char* hash_path, size_t hash_cap) {
    if (img_path && img_cap) {
        int n = flat
            ? snprintf(img_path, img_cap, "%s/%s%s.%s",
                       base_dir, APPLINKS_TMP_PREFIX, bundle, ext ? ext : "png")
            : snprintf(img_path, img_cap, "%s/icons/%s.%s",
                       base_dir, bundle, ext ? ext : "png");
        if (n < 0 || (size_t)n >= img_cap) {
            img_path[0] = '\0';
            return false;
        }
    }
    if (hash_path && hash_cap) {
        int n = flat
            ? snprintf(hash_path, hash_cap, "%s/%s%s.hash",
                       base_dir, APPLINKS_TMP_PREFIX, bundle)
            : snprintf(hash_path, hash_cap, "%s/icons/%s.hash", base_dir, bundle);
        if (n < 0 || (size_t)n >= hash_cap) {
            hash_path[0] = '\0';
            return false;
        }
    }
    return true;
}

static bool detect_icon_ext(const uint8_t* data, size_t len, const char** out_ext) {
    static const uint8_t png_sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (!data || !out_ext) return false;
    if (len >= sizeof(png_sig) && memcmp(data, png_sig, sizeof(png_sig)) == 0) {
        *out_ext = "png";
        return true;
    }
    if (len >= 3 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF) {
        *out_ext = "jpg";
        return true;
    }
    return false;
}

static bool find_cached_icon(const char* base_dir, bool flat, const char* bundle,
                             const uint8_t* expected_hash, size_t expected_hash_len,
                             char* out_path, size_t out_cap,
                             const char** out_ext) {
    static const char* exts[2] = { "png", "jpg" };
    struct stat st;
    char p_img[512], p_hash[512];
    bool found = false;
    const char* matched_ext = NULL;

    if (out_path && out_cap) out_path[0] = '\0';
    if (out_ext) *out_ext = NULL;

    for (size_t i = 0; i < 2; i++) {
        if (!icon_paths_for(base_dir, flat, bundle, exts[i], p_img, sizeof(p_img), NULL, 0))
            continue;
        if (stat(p_img, &st) == 0 && st.st_size > 0) {
            if (out_path && out_cap) snprintf(out_path, out_cap, "%s", p_img);
            matched_ext = exts[i];
            found = true;
            break;
        }
    }
    if (!found) return false;
    if (expected_hash_len == 0) {
        if (out_ext) *out_ext = matched_ext;
        return true;
    }

    if (!icon_paths_for(base_dir, flat, bundle, NULL, NULL, 0, p_hash, sizeof(p_hash)))
        return false;
    FILE* f = fopen(p_hash, "r");
    if (!f) {
        if (out_path && out_cap) out_path[0] = '\0';
        return false;
    }
    char cached_hex[APPLINKS_MAX_HASH * 2 + 4];
    size_t n = fread(cached_hex, 1, sizeof(cached_hex) - 1, f);
    fclose(f);
    cached_hex[n] = '\0';
    while (n > 0 && (cached_hex[n - 1] == '\n' || cached_hex[n - 1] == '\r'))
        cached_hex[--n] = '\0';

    char want_hex[APPLINKS_MAX_HASH * 2 + 1];
    applinks_hash_to_hex(expected_hash, expected_hash_len, want_hex, sizeof(want_hex));
    if (strcmp(cached_hex, want_hex) == 0) {
        if (out_ext) *out_ext = matched_ext;
        return true;
    }
    if (out_path && out_cap) out_path[0] = '\0';
    return false;
}

typedef struct {
    char   name[256];
    time_t mtime;
    size_t size;
} cache_entry_t;

static int cmp_cache_entry_oldest(const void* a, const void* b) {
    const cache_entry_t* ea = (const cache_entry_t*)a;
    const cache_entry_t* eb = (const cache_entry_t*)b;
    if (ea->mtime < eb->mtime) return -1;
    if (ea->mtime > eb->mtime) return 1;
    return strcmp(ea->name, eb->name);
}

static bool has_suffix(const char* s, const char* suf) {
    size_t sl = strlen(s), sufl = strlen(suf);
    return sl > sufl && strcmp(s + sl - sufl, suf) == 0;
}

/* Bound flat transient icon files (carplay_icon_*) in tmp_dir by total bytes and count. */
static void prune_icon_cache(const char* tmp_dir, const char* keep_bundle) {
    if (!tmp_dir || !*tmp_dir) return;
    const size_t pfx_len = strlen(APPLINKS_TMP_PREFIX);

    DIR* d = opendir(tmp_dir);
    if (!d) return;

    size_t cap = 64, count = 0;
    size_t total_bytes = 0;
    cache_entry_t* entries = (cache_entry_t*)malloc(cap * sizeof(cache_entry_t));
    if (!entries) { closedir(d); return; }

    struct dirent* de;
    while ((de = readdir(d)) != NULL) {
        const char* nm = de->d_name;
        if (strncmp(nm, APPLINKS_TMP_PREFIX, pfx_len) != 0) continue;
        if (!has_suffix(nm, ".png") && !has_suffix(nm, ".jpg")) continue;
        char full[600];
        int fn = snprintf(full, sizeof(full), "%s/%s", tmp_dir, nm);
        if (fn < 0 || (size_t)fn >= sizeof(full)) continue;
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (count == cap) {
            if (cap >= 4096) break;
            size_t ncap = cap * 2;
            cache_entry_t* ne = (cache_entry_t*)realloc(entries, ncap * sizeof(cache_entry_t));
            if (!ne) break;
            entries = ne;
            cap = ncap;
        }
        snprintf(entries[count].name, sizeof(entries[count].name), "%s", nm);
        entries[count].mtime = st.st_mtime;
        entries[count].size = (size_t)st.st_size;
        total_bytes += (size_t)st.st_size;
        count++;
    }
    closedir(d);

    if (total_bytes <= APPLINKS_MAX_CACHE_BYTES && count <= APPLINKS_MAX_CACHE_FILES) {
        free(entries);
        return;
    }

    qsort(entries, count, sizeof(cache_entry_t), cmp_cache_entry_oldest);
    size_t keep_len = keep_bundle ? strlen(keep_bundle) : 0;
    size_t remaining = count;
    for (size_t i = 0; i < count; i++) {
        if (total_bytes <= APPLINKS_MAX_CACHE_BYTES && remaining <= APPLINKS_MAX_CACHE_FILES)
            break;
        const char* rest = entries[i].name + pfx_len;
        size_t rlen = strlen(rest);
        if (keep_len > 0 && rlen == keep_len + 4 &&
            memcmp(rest, keep_bundle, keep_len) == 0 &&
            rest[keep_len] == '.') {
            continue;
        }
        char full[600];
        if (snprintf(full, sizeof(full), "%s/%s", tmp_dir, entries[i].name) < (int)sizeof(full)) {
            unlink(full);
        }
        size_t nlen = strlen(entries[i].name);
        if (nlen > 4) {
            char stem[256];
            size_t slen = nlen - 4;
            if (slen >= sizeof(stem)) slen = sizeof(stem) - 1;
            memcpy(stem, entries[i].name, slen);
            stem[slen] = '\0';
            if (snprintf(full, sizeof(full), "%s/%s.hash", tmp_dir, stem) < (int)sizeof(full)) {
                unlink(full);
            }
        }
        if (total_bytes >= entries[i].size) total_bytes -= entries[i].size;
        else total_bytes = 0;
        if (remaining > 0) remaining--;
    }
    free(entries);
}

/* Remove all flat transient session icons (carplay_icon_*) directly from tmp_dir
 * on phone disconnect. Persistent saved-preset icons live in g_persist_dir and are
 * never touched here. */
static void purge_tmp_icons(const char* tmp_dir) {
    if (!tmp_dir || !*tmp_dir) return;
    const size_t pfx_len = strlen(APPLINKS_TMP_PREFIX);

    DIR* d = opendir(tmp_dir);
    if (!d) return;

    size_t removed = 0;
    struct dirent* de;
    while ((de = readdir(d)) != NULL) {
        const char* nm = de->d_name;
        if (strncmp(nm, APPLINKS_TMP_PREFIX, pfx_len) != 0) continue;
        if (!has_suffix(nm, ".png") && !has_suffix(nm, ".jpg") &&
            !has_suffix(nm, ".hash") && !has_suffix(nm, ".tmp")) {
            continue;
        }
        char full[600];
        if (snprintf(full, sizeof(full), "%s/%s", tmp_dir, nm) < (int)sizeof(full)) {
            if (unlink(full) == 0) removed++;
        }
    }
    closedir(d);
    if (removed > 0) {
        LOG_INFO(LOG_MODULE, "Purged %zu transient icon files from %s", removed, tmp_dir);
    }
}

/* ---------- iAP2 builders / parsers ---------- */

size_t applinks_build_start(uint8_t* out, size_t out_max, uint16_t max_items, uint16_t icon_size) {
    uint8_t cats[8];
    uint8_t be[2];
    size_t off = 0, w, cats_len;
    if (!out || out_max < 24) return 0;

    /* param 0: CarPlay categories group containing void subparam 0 -> ALL categories */
    cats_len = iap2_build_tlv(cats, sizeof(cats), 0, NULL, 0);
    if (!cats_len) return 0;
    w = iap2_build_tlv(out + off, out_max - off, 0, cats, cats_len);
    if (!w) return 0;
    off += w;

    /* param 1: max items (0 = all apps, no 32 cap) */
    write_be16(be, max_items);
    w = iap2_build_tlv(out + off, out_max - off, 1, be, 2);
    if (!w) return 0;
    off += w;

    /* param 2: icon size in px */
    write_be16(be, icon_size);
    w = iap2_build_tlv(out + off, out_max - off, 2, be, 2);
    if (!w) return 0;
    off += w;

    return off;
}

size_t applinks_build_stop(uint8_t* out, size_t out_max) {
    (void)out;
    (void)out_max;
    return 0; /* StopAppLinks 0xAD02 carries an empty payload */
}

size_t applinks_build_request_icon(uint8_t* out, size_t out_max, const char* bundle_id) {
    if (!out || !bundle_id || !*bundle_id) return 0;
    return iap2_build_tlv_str(out, out_max, 0, bundle_id);
}

static bool parse_app_entry(const uint8_t* buf, size_t len, applinks_app_t* out) {
    iap2_tlv_t t;
    bool has_idx = false, has_bundle = false, has_name = false, has_cat = false;

    memset(out, 0, sizeof(*out));
    for (size_t off = 0; off < len && iap2_parse_tlv(buf + off, len - off, &t); off += t.len) {
        switch (t.id) {
            case 0: /* index (u16) */
                if (t.value_len != 2) return false;
                out->index = read_be16(t.value);
                has_idx = true;
                break;
            case 1: /* bundle ID */
                if (!applinks_sanitize_bundle((const char*)t.value, t.value_len,
                                              out->bundle, sizeof(out->bundle))) {
                    return false;
                }
                has_bundle = true;
                break;
            case 2: /* display name */
                copy_clean_text(t.value, t.value_len, out->name, sizeof(out->name));
                has_name = (out->name[0] != '\0');
                break;
            case 3: /* category (u16) */
                if (t.value_len != 2) return false;
                out->category = read_be16(t.value);
                has_cat = true;
                break;
            case 4: /* iconDataHash */
                if (t.value_len > 0) {
                    size_t copy = t.value_len < APPLINKS_MAX_HASH ? t.value_len : APPLINKS_MAX_HASH;
                    memcpy(out->hash, t.value, copy);
                    out->hash_len = (uint8_t)copy;
                }
                break;
            default:
                break;
        }
    }
    if (!has_idx || !has_bundle) return false;
    if (!has_name) snprintf(out->name, sizeof(out->name), "%s", out->bundle);
    (void)has_cat;
    out->present = true;
    return true;
}

static void commit_stage(applinks_catalog_t* cat) {
    memcpy(cat->apps, cat->stage, sizeof(cat->apps));
    cat->total = cat->stage_total;
    cat->received = cat->stage_received;
    cat->complete = true;
    cat->assembling = false;
}

bool applinks_parse_update(applinks_catalog_t* cat, const uint8_t* payload, size_t payload_len,
                           bool* completed_out) {
    iap2_tlv_t t;
    bool have_state = false, have_total = false, have_entries = false;
    uint8_t state = 0;
    uint16_t total = 0;

    if (completed_out) *completed_out = false;
    if (!cat || (!payload && payload_len > 0)) return false;

    /* Pass 1: inspect top-level metadata (state & total count). */
    for (size_t off = 0; off < payload_len && iap2_parse_tlv(payload + off, payload_len - off, &t); off += t.len) {
        if (t.id == 0 && t.value_len == 1) {
            state = t.value[0];
            have_state = true;
        } else if (t.id == 2 && t.value_len == 2) {
            total = read_be16(t.value);
            have_total = true;
        } else if (t.id == 1) {
            have_entries = true;
        }
    }

    if (have_state) {
        cat->state = state;
        cat->state_known = true;
        if (state != 2) {
            memset(cat->apps, 0, sizeof(cat->apps));
            memset(cat->stage, 0, sizeof(cat->stage));
            cat->total = 0;
            cat->received = 0;
            cat->stage_total = 0;
            cat->stage_received = 0;
            cat->stage_skipped = 0;
            cat->assembling = false;
            cat->complete = true;
            if (completed_out) *completed_out = true;
            return true;
        }
    }

    if (!cat->state_known && have_entries) {
        cat->state = 2; /* allow entry-only chunks if state arrived earlier */
        cat->state_known = true;
    }

    if (have_total) {
        uint16_t capped = total <= APPLINKS_MAX_APPS ? total : APPLINKS_MAX_APPS;
        bool need_reset = !cat->assembling || cat->stage_total != capped || !have_entries;
        if (!need_reset && have_state && cat->stage_received > 0) {
            /* Repeated param 0 (state) + param 2 (total) on chunk 2+ of the same
             * snapshot must NOT wipe chunk 1 unless entries collide, restart at 0,
             * or exceed remaining stage_total (indicating a new snapshot). */
            uint32_t incoming_entries = 0;
            for (size_t off = 0; off < payload_len && iap2_parse_tlv(payload + off, payload_len - off, &t); off += t.len) {
                applinks_app_t probe;
                if (t.id != 1) continue;
                incoming_entries++;
                if (parse_app_entry(t.value, t.value_len, &probe) && probe.index < APPLINKS_MAX_APPS) {
                    if (cat->stage[probe.index].present || probe.index == 0) {
                        need_reset = true;
                    }
                }
            }
            if ((uint32_t)cat->stage_received + (uint32_t)cat->stage_skipped + incoming_entries > (uint32_t)capped) {
                need_reset = true;
            }
        }
        if (need_reset) {
            memset(cat->stage, 0, sizeof(cat->stage));
            cat->stage_total = capped;
            cat->stage_received = 0;
            cat->stage_skipped = 0;
            cat->assembling = true;
        }
        if (capped == 0) {
            commit_stage(cat);
            if (completed_out) *completed_out = true;
            return true;
        }
    }

    if (!cat->assembling) {
        if (!have_entries) return have_state;
        memset(cat->stage, 0, sizeof(cat->stage));
        cat->stage_total = 0;
        cat->stage_received = 0;
        cat->stage_skipped = 0;
        cat->assembling = true;
    }

    /* Pass 2: ingest app entries. */
    for (size_t off = 0; off < payload_len && iap2_parse_tlv(payload + off, payload_len - off, &t); off += t.len) {
        applinks_app_t app;
        if (t.id != 1) continue;
        if (!parse_app_entry(t.value, t.value_len, &app) || app.index >= APPLINKS_MAX_APPS) {
            /* Count rejected/out-of-range items so a bad entry never wedges chunked completion. */
            if (cat->stage_skipped < APPLINKS_MAX_APPS) cat->stage_skipped++;
            continue;
        }
        if (!cat->stage[app.index].present) cat->stage_received++;
        cat->stage[app.index] = app;
    }

    if (cat->stage_total > 0) {
        if ((uint32_t)cat->stage_received + (uint32_t)cat->stage_skipped >= (uint32_t)cat->stage_total) {
            commit_stage(cat);
            if (completed_out) *completed_out = true;
        }
    } else if (have_state && have_entries) {
        /* Single-packet update without param 2 (total): commit immediately. */
        cat->stage_total = cat->stage_received;
        commit_stage(cat);
        if (completed_out) *completed_out = true;
    }
    return true;
}

bool applinks_parse_app_icon_rsp(const uint8_t* payload, size_t payload_len,
                                 applinks_icon_rsp_t* out_rsp) {
    iap2_tlv_t t;
    bool have_bundle = false, have_status = false;

    if (!out_rsp || (!payload && payload_len > 0)) return false;
    memset(out_rsp, 0, sizeof(*out_rsp));
    for (size_t off = 0; off < payload_len && iap2_parse_tlv(payload + off, payload_len - off, &t); off += t.len) {
        switch (t.id) {
            case 0:
                if (!applinks_sanitize_bundle((const char*)t.value, t.value_len,
                                              out_rsp->bundle, sizeof(out_rsp->bundle))) {
                    return false;
                }
                have_bundle = true;
                break;
            case 1:
                if (t.value_len != 1) return false;
                out_rsp->status = t.value[0];
                have_status = true;
                break;
            case 2:
                if (t.value_len != 1) return false;
                out_rsp->ft_id = t.value[0];
                out_rsp->has_ft_id = true;
                break;
            case 3:
                if (t.value_len > 0) {
                    size_t c = t.value_len < APPLINKS_MAX_HASH ? t.value_len : APPLINKS_MAX_HASH;
                    memcpy(out_rsp->hash, t.value, c);
                    out_rsp->hash_len = (uint8_t)c;
                }
                break;
            default:
                break;
        }
    }
    return have_bundle && have_status;
}

bool applinks_extract_setup_bundle(const uint8_t* meta, size_t meta_len,
                                   char* out_bundle, size_t out_cap) {
    if (!meta || meta_len == 0 || !out_bundle || out_cap < 2) return false;

    /* Apple setupData for type 8 is uint16 len + NUL-terminated UTF-8 bundleID. */
    if (meta_len >= 4) {
        uint16_t be_len = read_be16(meta);
        uint16_t le_len = (uint16_t)(meta[0] | ((uint16_t)meta[1] << 8));
        if (be_len > 0 && (size_t)be_len <= meta_len - 2) {
            if (applinks_sanitize_bundle((const char*)(meta + 2), be_len, out_bundle, out_cap))
                return true;
        }
        if (le_len > 0 && (size_t)le_len <= meta_len - 2) {
            if (applinks_sanitize_bundle((const char*)(meta + 2), le_len, out_bundle, out_cap))
                return true;
        }
    }

    /* Raw NUL-terminated fallback */
    return applinks_sanitize_bundle((const char*)meta, meta_len, out_bundle, out_cap);
}

/* ---------- Bus publishing (off-lock, chunked within 64 KiB cap) ---------- */

static void append_sanitized_val(char* dst, size_t dst_cap, const char* src) {
    size_t j = 0;
    if (!dst || dst_cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    for (size_t i = 0; src[i] && j + 2 < dst_cap; i++) {
        char c = src[i];
        if (c == '\\') {
            if (j + 2 < dst_cap) { dst[j++] = '\\'; dst[j++] = '\\'; }
        } else if (c == '|') {
            if (j + 2 < dst_cap) { dst[j++] = '\\'; dst[j++] = 'p'; }
        } else if (c == '\r' || c == '\n') {
            dst[j++] = ' ';
        } else {
            dst[j++] = c;
        }
    }
    dst[j] = '\0';
}

static void publish_empty_catalog(uint8_t state, uint32_t pub_gen) {
    bus_text_builder_t b;
    uint8_t buf[256];
    bus_text_begin_with(&b, "applinks", buf, sizeof(buf));
    bus_text_int(&b, "state", (int64_t)state);
    bus_text_int(&b, "gen", (int64_t)pub_gen);
    bus_text_int(&b, "part", 0);
    bus_text_int(&b, "parts", 1);
    bus_text_int(&b, "n", 0);
    bus_send_text(EVT_APPLINKS_CATALOG, BUS_FLAG_STICKY, &b);
}

typedef struct {
    char   line[1024];
    size_t line_len;
} formatted_app_t;

/* Runs disk scan outside g_lock on icon_worker_main. Checks transient tmp_dir and
 * read-only persist_dir (saved 1-8 presets) in one pass, collects missing icons for
 * download to tmp_dir, then re-acquires g_lock to verify snap_gen == g_session_gen
 * before publishing chunks <= 64 KiB (prevents overwriting a newer disconnect/switch
 * empty sticky catalog). */
static void publish_catalog_offlock(const applinks_catalog_t* cat, const char* tmp_dir,
                                    const char* persist_dir, uint32_t snap_gen,
                                    icon_req_t* missing_out, size_t* missing_count_out) {
    if (missing_count_out) *missing_count_out = 0;
    if (cat->state != 2) {
        bool sent = false;
        pthread_mutex_lock(&g_lock);
        if (!g_worker_shutdown && g_session_gen == snap_gen) {
            uint32_t pub_gen = ++g_catalog_pub_gen;
            publish_empty_catalog(cat->state, pub_gen);
            sent = true;
        }
        pthread_mutex_unlock(&g_lock);
        if (sent) LOG_INFO(LOG_MODULE, "Published catalog: state=%u count=0", (unsigned)cat->state);
        return;
    }

    formatted_app_t* items = (formatted_app_t*)calloc(APPLINKS_MAX_APPS, sizeof(formatted_app_t));
    if (!items) return;

    size_t emit_total = 0;
    size_t missing_n = 0;
    char hash_hex[APPLINKS_MAX_HASH * 2 + 1];
    char clean_name[APPLINKS_MAX_NAME * 2 + 4];
    char icon_path[512];

    /* Scan all 256 slots (handles 0-based, 1-based, and sparse indices). */
    for (uint16_t i = 0; i < APPLINKS_MAX_APPS; i++) {
        const applinks_app_t* a = &cat->apps[i];
        if (!a->present || a->bundle[0] == '\0') continue;

        applinks_hash_to_hex(a->hash, a->hash_len, hash_hex, sizeof(hash_hex));
        append_sanitized_val(clean_name, sizeof(clean_name), a->name);

        const char* cached_ext = NULL;
        const char* icon_field = "";
        icon_path[0] = '\0';
        bool cached = find_cached_icon(tmp_dir, true, a->bundle, a->hash, a->hash_len,
                                       icon_path, sizeof(icon_path), &cached_ext);
        if (cached && cached_ext) {
            /* Compact extension ("png"/"jpg") expands against flat dir=tmp_dir in Java. */
            icon_field = cached_ext;
        } else if (persist_dir && *persist_dir && strcmp(persist_dir, tmp_dir) != 0 &&
                   find_cached_icon(persist_dir, false, a->bundle, a->hash, a->hash_len,
                                    icon_path, sizeof(icon_path), &cached_ext)) {
            /* Already pinned for a saved 1-8 preset with matching hash: reuse directly. */
            cached = true;
            icon_field = icon_path;
        }
        if (!cached && missing_out && missing_n < ICON_QUEUE_CAP) {
            snprintf(missing_out[missing_n].bundle, sizeof(missing_out[missing_n].bundle),
                     "%s", a->bundle);
            memcpy(missing_out[missing_n].hash, a->hash, sizeof(a->hash));
            missing_out[missing_n].hash_len = a->hash_len;
            missing_n++;
        }

        int ln = snprintf(items[emit_total].line, sizeof(items[emit_total].line),
                          "%u|%s|%s|%s|%s",
                          (unsigned)a->category, hash_hex, a->bundle, icon_field, clean_name);
        if (ln > 0 && (size_t)ln < sizeof(items[emit_total].line)) {
            items[emit_total].line_len = (size_t)ln;
            emit_total++;
        }
    }

    if (missing_count_out) *missing_count_out = missing_n;

    if (emit_total == 0) {
        bool sent = false;
        pthread_mutex_lock(&g_lock);
        if (!g_worker_shutdown && g_session_gen == snap_gen) {
            uint32_t pub_gen = ++g_catalog_pub_gen;
            publish_empty_catalog(cat->state, pub_gen);
            sent = true;
        }
        pthread_mutex_unlock(&g_lock);
        free(items);
        if (sent) LOG_INFO(LOG_MODULE, "Published catalog: state=%u count=0", (unsigned)cat->state);
        return;
    }

    /* Partition emit_total entries into chunks <= BUS_CATALOG_CHUNK_SOFT_CAP. */
    size_t chunk_start[APPLINKS_MAX_APPS];
    size_t chunk_count[APPLINKS_MAX_APPS];
    size_t parts = 0;
    size_t idx = 0;
    while (idx < emit_total && parts < APPLINKS_MAX_APPS) {
        size_t start = idx;
        size_t est = 256u + strlen(tmp_dir);
        while (idx < emit_total) {
            size_t add = 16u + items[idx].line_len;
            if (idx > start && est + add > BUS_CATALOG_CHUNK_SOFT_CAP) break;
            est += add;
            idx++;
        }
        chunk_start[parts] = start;
        chunk_count[parts] = idx - start;
        parts++;
    }

    uint32_t pub_gen = 0;
    bool sent = false;
    pthread_mutex_lock(&g_lock);
    if (!g_worker_shutdown && g_session_gen == snap_gen) {
        pub_gen = ++g_catalog_pub_gen;
        for (size_t p = 0; p < parts; p++) {
            bus_text_builder_t b;
            if (bus_text_begin_heap(&b, "applinks", BUS_TEXT_BUILDER_LARGE_CAP) != HOOK_OK) break;
            bus_text_int(&b, "state", (int64_t)cat->state);
            bus_text_int(&b, "gen", (int64_t)pub_gen);
            bus_text_int(&b, "part", (int64_t)p);
            bus_text_int(&b, "parts", (int64_t)parts);
            bus_text_str(&b, "dir", tmp_dir);
            char key[16];
            for (size_t k = 0; k < chunk_count[p]; k++) {
                snprintf(key, sizeof(key), "a.%u", (unsigned)k);
                bus_text_str(&b, key, items[chunk_start[p] + k].line);
            }
            bus_text_int(&b, "n", (int64_t)chunk_count[p]);
            uint8_t flags = (p + 1 == parts) ? BUS_FLAG_STICKY : 0;
            bus_send_text(EVT_APPLINKS_CATALOG, flags, &b);
        }
        sent = true;
    }
    pthread_mutex_unlock(&g_lock);

    free(items);
    if (sent) {
        LOG_INFO(LOG_MODULE, "Published catalog: state=%u count=%zu parts=%zu gen=%u",
                 (unsigned)cat->state, emit_total, parts, (unsigned)pub_gen);
    }
}

static void publish_icon_event(const char* bundle, const char* hash_hex, const char* path) {
    bus_text_builder_t b;
    uint8_t buf[1024];
    bus_text_begin_with(&b, "applinks_icon", buf, sizeof(buf));
    bus_text_str(&b, "bundle", bundle ? bundle : "");
    bus_text_str(&b, "hash", hash_hex ? hash_hex : "");
    bus_text_str(&b, "path", path ? path : "");
    bus_send_text(EVT_APPLINKS_ICON, 0, &b);
}

/* ---------- Icon disk save (runs exclusively on icon_worker_main) ---------- */

static bool write_all_eintr(int fd, const uint8_t* data, size_t len) {
    size_t written = 0;
    while (written < len) {
        ssize_t w = write(fd, data + written, len - written);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (w == 0) return false;
        written += (size_t)w;
    }
    return true;
}

/* On QNX /tmp (/dev/shmem), rename() returns EXDEV (18). Latch once so we
 * don't double-write every transient icon after the first EXDEV/ENOSYS. */
static bool g_tmp_rename_unsupported = false;

static bool write_file_atomic_or_direct(const char* dst_path, const uint8_t* data, size_t len) {
    char p_tmp[520];
    if (!g_tmp_rename_unsupported &&
        snprintf(p_tmp, sizeof(p_tmp), "%s.tmp", dst_path) < (int)sizeof(p_tmp)) {
        int fd = open(p_tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            bool ok = write_all_eintr(fd, data, len);
            close(fd);
            if (ok && rename(p_tmp, dst_path) == 0) return true;
            int rerr = errno;
            unlink(p_tmp);
            if (ok && (rerr == EXDEV || rerr == ENOSYS || rerr == EPERM)) {
                g_tmp_rename_unsupported = true;
            }
        }
    }
    /* Direct write fallback for QNX /tmp (/dev/shmem). */
    int fd = open(dst_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;
    bool ok = write_all_eintr(fd, data, len);
    close(fd);
    if (!ok) {
        unlink(dst_path);
        return false;
    }
    return true;
}

static void save_icon_file(const char* tmp_dir, const char* bundle,
                           const uint8_t* hash, size_t hash_len,
                           const uint8_t* data, size_t len, uint32_t job_gen) {
    const char* ext = NULL;
    char p_img[512], p_alt[512], p_hash[512];
    char hash_hex[APPLINKS_MAX_HASH * 2 + 1];

    if (!detect_icon_ext(data, len, &ext)) return;
    /* Never call mkdir on existing /tmp (QNX /dev/shmem does not allow subdirs). */
    struct stat st;
    if (stat(tmp_dir, &st) != 0) {
        if (mkdir_p(tmp_dir) != 0) {
            LOG_WARN(LOG_MODULE, "Failed to create tmp icon dir %s (errno=%d)", tmp_dir, errno);
            return;
        }
    }

    if (!icon_paths_for(tmp_dir, true, bundle, ext, p_img, sizeof(p_img), p_hash, sizeof(p_hash)))
        return;

    if (!write_file_atomic_or_direct(p_img, data, len)) return;

    /* Remove opposite extension so an older .png cannot shadow a newly cached .jpg. */
    const char* alt_ext = strcmp(ext, "png") == 0 ? "jpg" : "png";
    if (icon_paths_for(tmp_dir, true, bundle, alt_ext, p_alt, sizeof(p_alt), NULL, 0)) {
        unlink(p_alt);
    }

    applinks_hash_to_hex(hash, hash_len, hash_hex, sizeof(hash_hex));
    if (hash_len > 0) {
        char line[APPLINKS_MAX_HASH * 2 + 4];
        int hn = snprintf(line, sizeof(line), "%s\n", hash_hex);
        if (hn > 0) {
            (void)write_file_atomic_or_direct(p_hash, (const uint8_t*)line, (size_t)hn);
        }
    } else {
        /* Avoid leaving a stale .hash beside a hashless manual icon refresh. */
        unlink(p_hash);
    }

    prune_icon_cache(tmp_dir, bundle);
    bool sent = false;
    pthread_mutex_lock(&g_lock);
    if (!g_worker_shutdown && g_session_gen == job_gen) {
        publish_icon_event(bundle, hash_hex, p_img);
        sent = true;
    }
    pthread_mutex_unlock(&g_lock);
    if (sent) LOG_INFO(LOG_MODULE, "Cached transient icon %s (%zu bytes)", p_img, len);
}

static void discard_save_queue_locked(void) {
    while (g_save_count > 0) {
        free(g_save_q[g_save_head].data);
        memset(&g_save_q[g_save_head], 0, sizeof(g_save_q[g_save_head]));
        g_save_head = (g_save_head + 1) % SAVE_QUEUE_CAP;
        g_save_count--;
    }
}

/* ---------- Icon & catalog worker ---------- */

static void* icon_worker_main(void* arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_lock);
        while (!g_worker_shutdown &&
               !g_purge_tmp_dirty &&
               g_save_count == 0 &&
               !g_pending_cat_dirty &&
               !(g_retry_start && g_retry_start_left > 0) &&
               g_q_count == 0) {
            pthread_cond_wait(&g_cond, &g_lock);
        }

        /* Exit immediately on shutdown without writing more transient icons to /tmp. */
        if (g_worker_shutdown) {
            g_worker_exited = true;
            pthread_cond_broadcast(&g_cond);
            pthread_mutex_unlock(&g_lock);
            return NULL;
        }

        /* 0. Purge transient /tmp icons after phone disconnect / new session before any writes. */
        if (g_purge_tmp_dirty) {
            char tmp_dir[256];
            snprintf(tmp_dir, sizeof(tmp_dir), "%s", g_cache_dir);
            g_purge_tmp_dirty = false;
            pthread_mutex_unlock(&g_lock);

            purge_tmp_icons(tmp_dir);
            continue;
        }

        /* 1. Drain queued icon writes off the iAP2 receive path. */
        if (g_save_count > 0) {
            icon_save_job_t job = g_save_q[g_save_head];
            memset(&g_save_q[g_save_head], 0, sizeof(g_save_q[g_save_head]));
            g_save_head = (g_save_head + 1) % SAVE_QUEUE_CAP;
            g_save_count--;
            pthread_mutex_unlock(&g_lock);

            save_icon_file(job.base_dir, job.bundle, job.hash, job.hash_len,
                           job.data, job.len, job.gen);
            free(job.data);
            continue;
        }

        /* 2. Publish pending catalog off-lock (single disk pass -> bus + missing icon queue). */
        if (g_pending_cat_dirty) {
            /* Keep ~150 KiB catalog off the QNX pthread stack (default thread stack is <= 128 KiB). */
            g_worker_snap = g_pending_cat;
            char tmp_dir[256], persist_dir[256];
            snprintf(tmp_dir, sizeof(tmp_dir), "%s", g_cache_dir);
            snprintf(persist_dir, sizeof(persist_dir), "%s", g_persist_dir);
            uint32_t snap_gen = g_pending_cat_gen;
            bool want_icons = g_pending_cat_enqueue_icons && g_identified_icons && g_runtime_active;
            g_pending_cat_dirty = false;
            g_pending_cat_enqueue_icons = false;
            pthread_mutex_unlock(&g_lock);

            icon_req_t* missing = want_icons
                ? (icon_req_t*)malloc(ICON_QUEUE_CAP * sizeof(icon_req_t))
                : NULL;
            size_t missing_n = 0;
            publish_catalog_offlock(&g_worker_snap, tmp_dir, persist_dir, snap_gen, missing, &missing_n);

            if (missing) {
                pthread_mutex_lock(&g_lock);
                if (!g_worker_shutdown && g_session_gen == snap_gen && g_identified_icons && g_runtime_active) {
                    g_q_head = 0;
                    g_q_count = 0;
                    for (size_t i = 0; i < missing_n && g_q_count < ICON_QUEUE_CAP; i++) {
                        g_icon_q[g_q_count++] = missing[i];
                    }
                }
                pthread_mutex_unlock(&g_lock);
                free(missing);
            }
            continue;
        }

        /* 3. Retry StartAppLinks (0xAD00) if initial inject hit full queue. */
        if (g_retry_start && g_retry_start_left > 0) {
            uint32_t rgen = g_retry_start_gen;
            struct timespec dl;
            deadline_after_ms(&dl, START_RETRY_DELAY_MS);
            pthread_cond_timedwait(&g_cond, &g_lock, &dl);
            if (g_worker_shutdown || !g_retry_start || g_session_gen != rgen || !g_identified_links) {
                g_retry_start = false;
                pthread_mutex_unlock(&g_lock);
                continue;
            }
            g_retry_start_left--;
            pthread_mutex_unlock(&g_lock);

            uint8_t payload[32];
            size_t n = applinks_build_start(payload, sizeof(payload), 0, APPLINKS_DEFAULT_ICON_PX);
            if (n > 0 && hook_inject_message(IAP2_MSG_APPLINKS_START, payload, n) == HOOK_OK) {
                pthread_mutex_lock(&g_lock);
                if (g_session_gen == rgen) {
                    g_start_sent = true;
                    g_retry_start = false;
                }
                pthread_mutex_unlock(&g_lock);
                LOG_INFO(LOG_MODULE, "Sent StartAppLinks retry (0xAD00 max=0 iconSize=%u)",
                         APPLINKS_DEFAULT_ICON_PX);
            } else {
                pthread_mutex_lock(&g_lock);
                if (g_retry_start_left <= 0) g_retry_start = false;
                pthread_mutex_unlock(&g_lock);
            }
            continue;
        }

        /* 4. Request next missing icon via 0xAD03. */
        icon_req_t req = g_icon_q[g_q_head];
        g_q_head = (g_q_head + 1) % ICON_QUEUE_CAP;
        g_q_count--;
        uint32_t gen = g_session_gen;
        g_inflight = true;
        g_inflight_has_ft_id = false;
        g_inflight_ft_id = 0;
        g_inflight_done = false;
        g_inflight_gen = gen;
        snprintf(g_inflight_bundle, sizeof(g_inflight_bundle), "%s", req.bundle);
        pthread_mutex_unlock(&g_lock);

        uint8_t msg[256];
        size_t n = applinks_build_request_icon(msg, sizeof(msg), req.bundle);
        if (n > 0 && hook_inject_message(IAP2_MSG_APPLINKS_REQUEST_ICONS, msg, n) == HOOK_OK) {
            struct timespec dl;
            deadline_after_ms(&dl, ICON_WAIT_TIMEOUT_MS);
            pthread_mutex_lock(&g_lock);
            while (!g_worker_shutdown && g_inflight && !g_inflight_done &&
                   g_session_gen == gen && !g_pending_cat_dirty) {
                if (pthread_cond_timedwait(&g_cond, &g_lock, &dl) == ETIMEDOUT) break;
            }
            g_inflight = false;
            g_inflight_has_ft_id = false;
            pthread_mutex_unlock(&g_lock);
        } else {
            pthread_mutex_lock(&g_lock);
            g_inflight = false;
            g_inflight_has_ft_id = false;
            pthread_mutex_unlock(&g_lock);
        }
    }
}

static void ensure_worker_locked(void) {
    ensure_cond_init();
    if (g_worker_started || g_worker_shutdown) return;
    g_worker_exited = false;
    if (pthread_create(&g_worker_thread, NULL, icon_worker_main, NULL) == 0) {
        g_worker_started = true;
    } else {
        g_worker_exited = true;
    }
}

/* Typed file transfer callback from coverart_stream (under coverart recv_mutex).
 * Never performs disk I/O here; enqueues copy for icon_worker_main or wakes
 * worker immediately on cancellation (data == NULL / len == 0). */
static void on_applink_icon_file(uint8_t file_id, uint16_t setup_type,
                                 const uint8_t* meta, size_t meta_len,
                                 const uint8_t* data, size_t len, void* ctx) {
    char bundle[APPLINKS_MAX_BUNDLE] = {0};
    uint8_t hash[APPLINKS_MAX_HASH] = {0};
    uint8_t hash_len = 0;
    (void)ctx;

    if (setup_type != COVERART_FILE_APPLINK_ICON) return;
    ensure_cond_init();

    bool have_bundle = applinks_extract_setup_bundle(meta, meta_len, bundle, sizeof(bundle));
    bool is_cancel = (!data || len == 0);

    pthread_mutex_lock(&g_lock);

    /* Match against 0xAD04 fileTransferID binding from current session generation. */
    for (size_t i = 0; i < FT_MAP_SLOTS; i++) {
        if (g_ft_map[i].valid && g_ft_map[i].ft_id == file_id) {
            bool same_gen = (g_ft_map[i].gen == g_session_gen);
            if (same_gen) {
                if (!have_bundle && g_ft_map[i].bundle[0]) {
                    snprintf(bundle, sizeof(bundle), "%s", g_ft_map[i].bundle);
                    have_bundle = true;
                }
                if (have_bundle && strcmp(bundle, g_ft_map[i].bundle) == 0) {
                    memcpy(hash, g_ft_map[i].hash, g_ft_map[i].hash_len);
                    hash_len = g_ft_map[i].hash_len;
                }
            }
            g_ft_map[i].valid = false;
            break;
        }
    }

    if (is_cancel) {
        if (g_inflight &&
            ((have_bundle && strcmp(bundle, g_inflight_bundle) == 0) ||
             (g_inflight_has_ft_id && g_inflight_ft_id == file_id))) {
            g_inflight_done = true;
            pthread_cond_broadcast(&g_cond);
        }
        pthread_mutex_unlock(&g_lock);
        return;
    }

    /* Only fall back to g_inflight_bundle when no 0xAD04 ft_id was bound for the
     * current request (prevents misattributing a late post-timeout icon to another app). */
    if (!have_bundle && g_inflight && !g_inflight_has_ft_id && g_inflight_bundle[0]) {
        snprintf(bundle, sizeof(bundle), "%s", g_inflight_bundle);
        have_bundle = true;
    }

    /* Fallback to catalog hash if 0xAD04 lacked param 3 (scan all 256 slots). */
    if (have_bundle && hash_len == 0) {
        for (uint16_t i = 0; i < APPLINKS_MAX_APPS; i++) {
            if (g_catalog.apps[i].present && strcmp(g_catalog.apps[i].bundle, bundle) == 0) {
                memcpy(hash, g_catalog.apps[i].hash, g_catalog.apps[i].hash_len);
                hash_len = g_catalog.apps[i].hash_len;
                break;
            }
        }
    }

    if (have_bundle && g_inflight && strcmp(bundle, g_inflight_bundle) == 0) {
        g_inflight_done = true;
    }

    if (have_bundle && len <= COVERART_STREAM_MAX_FILE) {
        uint8_t* copy = (uint8_t*)malloc(len);
        if (copy) {
            memcpy(copy, data, len);
            if (g_save_count == SAVE_QUEUE_CAP) {
                /* Drop oldest pending save job if queue saturated. */
                free(g_save_q[g_save_head].data);
                memset(&g_save_q[g_save_head], 0, sizeof(g_save_q[g_save_head]));
                g_save_head = (g_save_head + 1) % SAVE_QUEUE_CAP;
                g_save_count--;
            }
            size_t tail = (g_save_head + g_save_count) % SAVE_QUEUE_CAP;
            snprintf(g_save_q[tail].base_dir, sizeof(g_save_q[tail].base_dir), "%s", g_cache_dir);
            snprintf(g_save_q[tail].bundle, sizeof(g_save_q[tail].bundle), "%s", bundle);
            memcpy(g_save_q[tail].hash, hash, hash_len);
            g_save_q[tail].hash_len = hash_len;
            g_save_q[tail].gen = g_session_gen;
            g_save_q[tail].data = copy;
            g_save_q[tail].len = len;
            g_save_count++;
            ensure_worker_locked();
        }
    }

    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_lock);
}

/* ---------- iAP2 session hooks ---------- */

static bool identify_has_msg(const uint8_t* buf, size_t len, uint16_t param_id, uint16_t msgid) {
    iap2_tlv_t t;
    if (!buf || len < 6) return false;
    if (!iap2_find_tlv(buf + 6, len - 6, param_id, &t)) return false;
    for (size_t i = 0; i + 1 < t.value_len; i += 2) {
        if (read_be16(t.value + i) == msgid) return true;
    }
    return false;
}

static size_t applinks_on_identify(hook_context_t* ctx, uint8_t* buf, size_t len, size_t max_len) {
    (void)ctx;
    (void)max_len;
    bool sent_ok = identify_has_msg(buf, len, IDENT_PARAM_SENT_BY_ACC, IAP2_MSG_APPLINKS_START) &&
                   identify_has_msg(buf, len, IDENT_PARAM_SENT_BY_ACC, IAP2_MSG_APPLINKS_STOP);
    bool recv_ok = identify_has_msg(buf, len, IDENT_PARAM_RECV_FROM_ACC, IAP2_MSG_APPLINKS_UPDATE);
    bool icons_ok = identify_has_msg(buf, len, IDENT_PARAM_SENT_BY_ACC, IAP2_MSG_APPLINKS_REQUEST_ICONS) &&
                    identify_has_msg(buf, len, IDENT_PARAM_RECV_FROM_ACC, IAP2_MSG_APPLINKS_APP_ICON);
    bool links = sent_ok && recv_ok;
    pthread_mutex_lock(&g_lock);
    g_identified_links = links;
    g_identified_icons = links && icons_ok;
    pthread_mutex_unlock(&g_lock);
    if (!links) {
        LOG_WARN(LOG_MODULE, "AppLinks not declared in Identify (0xAD00/0xAD01/0xAD02); StartAppLinks inactive");
    }
    return len;
}

static void trigger_start_applinks(bool force) {
    bool send_now = false;
    bool send_stop_first = false;
    uint32_t gen = 0;
    ensure_cond_init();
    pthread_mutex_lock(&g_lock);
    if (g_identified_links && (force || !g_start_sent)) {
        send_stop_first = force && g_start_sent;
        if (send_stop_first) {
            /* Drop any half-assembled chunked stage before requesting a fresh catalog. */
            g_catalog.assembling = false;
            g_catalog.stage_total = 0;
            g_catalog.stage_received = 0;
            g_catalog.stage_skipped = 0;
        }
        g_start_sent = true;
        g_retry_start = false;
        gen = g_session_gen;
        send_now = true;
    }
    pthread_mutex_unlock(&g_lock);
    if (!send_now) return;

    if (send_stop_first) {
        /* iOS accessoryd _iap2_appLinks_start() silently ignores 0xAD00 while
         * AppLinks is already started ([feature+0x68] != 0). Sending 0xAD02
         * first clears the started flag and removes the old subscriber so the
         * subsequent 0xAD00 triggers a fresh 0xAD01 update. */
        if (hook_inject_message(IAP2_MSG_APPLINKS_STOP, NULL, 0) == HOOK_OK) {
            LOG_INFO(LOG_MODULE, "Sent StopAppLinks (0xAD02) before StartAppLinks");
        }
    }

    uint8_t payload[32];
    size_t n = applinks_build_start(payload, sizeof(payload), 0, APPLINKS_DEFAULT_ICON_PX);
    if (n > 0) {
        if (hook_inject_message(IAP2_MSG_APPLINKS_START, payload, n) == HOOK_OK) {
            LOG_INFO(LOG_MODULE, "Sent StartAppLinks (0xAD00 max=0 iconSize=%u)", APPLINKS_DEFAULT_ICON_PX);
        } else {
            pthread_mutex_lock(&g_lock);
            if (g_session_gen == gen) {
                g_start_sent = false;
                if (g_runtime_active) {
                    g_retry_start = true;
                    g_retry_start_gen = gen;
                    g_retry_start_left = START_RETRY_MAX;
                    ensure_worker_locked();
                    pthread_cond_broadcast(&g_cond);
                }
            }
            pthread_mutex_unlock(&g_lock);
        }
    }
}

static bool applinks_on_message(hook_context_t* ctx, const iap2_frame_t* f) {
    if (!ctx || !f) return false;
    ensure_cond_init();

    if (ctx->direction == MSG_DIR_OUTGOING && f->msgid == IAP2_MSG_NOW_PLAYING_START) {
        if (ctx->identify_accepted && ctx->auth_done) {
            trigger_start_applinks(false);
        }
        return false;
    }

    if (ctx->direction != MSG_DIR_INCOMING) return false;

    if (f->msgid == IAP2_MSG_APPLINKS_UPDATE) {
        bool parsed = false;
        bool completed = false;
        uint8_t state = 0;
        uint16_t received = 0;
        uint16_t total = 0;
        pthread_mutex_lock(&g_lock);
        parsed = applinks_parse_update(&g_catalog, f->payload, f->payload_len, &completed);
        state = g_catalog.state;
        received = completed ? g_catalog.received : g_catalog.stage_received;
        total = completed ? g_catalog.total : g_catalog.stage_total;
        if (parsed && completed) {
            g_pending_cat = g_catalog;
            g_pending_cat_dirty = true;
            g_pending_cat_enqueue_icons = (g_catalog.state == 2);
            g_pending_cat_gen = g_session_gen;
            if (g_inflight) g_inflight_done = true;
            ensure_worker_locked();
            pthread_cond_broadcast(&g_cond);
        }
        pthread_mutex_unlock(&g_lock);
        LOG_INFO(LOG_MODULE, "Rx AppLinksUpdate (0xAD01): len=%zu ok=%d completed=%d state=%u apps=%u/%u",
                 f->payload_len, parsed ? 1 : 0, completed ? 1 : 0,
                 (unsigned)state, (unsigned)received, (unsigned)total);
        return false;
    }

    if (f->msgid == IAP2_MSG_APPLINKS_APP_ICON) {
        applinks_icon_rsp_t rsp;
        if (applinks_parse_app_icon_rsp(f->payload, f->payload_len, &rsp)) {
            if (rsp.status != 1) {
                LOG_INFO(LOG_MODULE, "Rx AppLinksIcon (0xAD04): bundle=%s status=%u (unavailable)",
                         rsp.bundle, (unsigned)rsp.status);
            }
            pthread_mutex_lock(&g_lock);
            if (rsp.status == 1 && rsp.has_ft_id) {
                /* Overwrite any existing slot carrying the same ft_id so reused
                 * fileTransferIDs never match a stale earlier entry first. */
                size_t slot = g_ft_next;
                bool replaced = false;
                for (size_t i = 0; i < FT_MAP_SLOTS; i++) {
                    if (g_ft_map[i].valid && g_ft_map[i].ft_id == rsp.ft_id) {
                        slot = i;
                        replaced = true;
                        break;
                    }
                }
                g_ft_map[slot].valid = true;
                g_ft_map[slot].ft_id = rsp.ft_id;
                g_ft_map[slot].gen = g_session_gen;
                snprintf(g_ft_map[slot].bundle, sizeof(g_ft_map[slot].bundle), "%s", rsp.bundle);
                memcpy(g_ft_map[slot].hash, rsp.hash, sizeof(rsp.hash));
                g_ft_map[slot].hash_len = rsp.hash_len;
                if (!replaced) g_ft_next = (g_ft_next + 1) % FT_MAP_SLOTS;

                if (g_inflight && strcmp(rsp.bundle, g_inflight_bundle) == 0) {
                    g_inflight_has_ft_id = true;
                    g_inflight_ft_id = rsp.ft_id;
                }
            } else if (g_inflight && strcmp(rsp.bundle, g_inflight_bundle) == 0) {
                /* Phone reported icon unavailable; unblock worker right away. */
                g_inflight_done = true;
                pthread_cond_broadcast(&g_cond);
            }
            pthread_mutex_unlock(&g_lock);
        }
        return false;
    }
    return false;
}

static void applinks_on_state(hook_context_t* ctx, int event, void* data) {
    (void)data;
    ensure_cond_init();
    if (event == HOOK_EVENT_IDENTIFY_START ||
        event == HOOK_EVENT_DISCONNECT ||
        event == HOOK_EVENT_SHUTDOWN) {
        uint32_t pub_gen = 0;
        pthread_mutex_lock(&g_lock);
        g_session_gen++;
        g_start_sent = false;
        g_retry_start = false;
        g_retry_start_left = 0;
        g_inflight = false;
        g_inflight_has_ft_id = false;
        g_inflight_done = true;
        g_q_head = g_q_count = 0;
        g_pending_cat_dirty = false;
        g_pending_cat_enqueue_icons = false;
        memset(g_ft_map, 0, sizeof(g_ft_map));
        memset(&g_catalog, 0, sizeof(g_catalog));
        if (event == HOOK_EVENT_DISCONNECT || event == HOOK_EVENT_SHUTDOWN) {
            g_identified_links = false;
            g_identified_icons = false;
        }
        pub_gen = ++g_catalog_pub_gen;
        /* Discard queued transient icon writes and schedule /tmp purge on worker
         * for disconnect, shutdown, and phone switches (IDENTIFY_START). */
        discard_save_queue_locked();
        g_purge_tmp_dirty = true;
        if (g_runtime_active && event != HOOK_EVENT_SHUTDOWN) ensure_worker_locked();
        /* Clear sticky catalog under g_lock so an in-flight off-lock scan from the
         * old session cannot overwrite Phone B / disconnected sticky state. */
        publish_empty_catalog(0, pub_gen);
        pthread_cond_broadcast(&g_cond);
        pthread_mutex_unlock(&g_lock);
        return;
    }

    if (event == HOOK_EVENT_RESYNC) {
        /* Transport switch (RFCOMM <-> Wi-Fi tunnel): drop stale in-flight
         * file-transfer bindings and partial catalog fragments before re-querying.
         * Keep g_start_sent intact so trigger_start_applinks(true) sends StopAppLinks
         * before StartAppLinks when already started. */
        pthread_mutex_lock(&g_lock);
        g_session_gen++;
        g_retry_start = false;
        g_retry_start_left = 0;
        g_inflight = false;
        g_inflight_has_ft_id = false;
        g_inflight_done = true;
        g_q_head = g_q_count = 0;
        g_pending_cat_dirty = false;
        g_pending_cat_enqueue_icons = false;
        memset(g_ft_map, 0, sizeof(g_ft_map));
        memset(&g_catalog, 0, sizeof(g_catalog));
        discard_save_queue_locked();
        pthread_cond_broadcast(&g_cond);
        pthread_mutex_unlock(&g_lock);
        trigger_start_applinks(true);
        return;
    }

    if (event == HOOK_EVENT_AUTH_DONE ||
        (event == HOOK_EVENT_IDENTIFY_OK && ctx && ctx->auth_done)) {
        trigger_start_applinks(false);
    }
}

static void applinks_on_cmd(uint16_t type, uint8_t flags, const uint8_t* payload, uint32_t len, void* ud) {
    (void)type; (void)flags; (void)ud;
    ensure_cond_init();
    if (len == 1 && payload && payload[0] == 1) {
        trigger_start_applinks(true);
        return;
    }
    if (len == 1 && payload && payload[0] == 2) {
        /* Replay current cached catalog chunks to Java without re-querying iPhone. */
        pthread_mutex_lock(&g_lock);
        if (g_catalog.complete && g_runtime_active) {
            bool had_pending = g_pending_cat_dirty;
            g_pending_cat = g_catalog;
            g_pending_cat_dirty = true;
            if (!had_pending) g_pending_cat_enqueue_icons = false;
            g_pending_cat_gen = g_session_gen;
            ensure_worker_locked();
            pthread_cond_broadcast(&g_cond);
        }
        pthread_mutex_unlock(&g_lock);
        return;
    }
    if (payload && len > 1 && len < APPLINKS_MAX_BUNDLE) {
        char bundle[APPLINKS_MAX_BUNDLE];
        if (!applinks_sanitize_bundle((const char*)payload, len, bundle, sizeof(bundle))) return;
        pthread_mutex_lock(&g_lock);
        if (g_identified_icons && g_runtime_active && g_q_count < ICON_QUEUE_CAP) {
            size_t tail = (g_q_head + g_q_count) % ICON_QUEUE_CAP;
            snprintf(g_icon_q[tail].bundle, sizeof(g_icon_q[tail].bundle), "%s", bundle);
            g_icon_q[tail].hash_len = 0;
            g_q_count++;
            ensure_worker_locked();
            pthread_cond_broadcast(&g_cond);
        }
        pthread_mutex_unlock(&g_lock);
    }
}

static void applinks_init(void) {
    if (!hook_process_is_dio_manager()) return;
    ensure_cond_init();
    pthread_mutex_lock(&g_lock);
    g_runtime_active = true;
    g_worker_shutdown = false;
    const char* env_tmp = getenv("CARPLAY_APPLINKS_TMP_DIR");
    if (!env_tmp || !*env_tmp) env_tmp = getenv("CARPLAY_APPLINKS_DIR");
    if (env_tmp && *env_tmp) snprintf(g_cache_dir, sizeof(g_cache_dir), "%s", env_tmp);
    const char* env_persist = getenv("CARPLAY_APPLINKS_PERSIST_DIR");
    if (env_persist && *env_persist) snprintf(g_persist_dir, sizeof(g_persist_dir), "%s", env_persist);
    pthread_mutex_unlock(&g_lock);

    coverart_set_typed_file_cb(on_applink_icon_file, NULL);
    bus_set_sticky(EVT_APPLINKS_CATALOG, true);
    bus_on(CMD_APPLINKS_REFRESH, applinks_on_cmd, NULL);
    LOG_INFO(LOG_MODULE, "AppLinks module initialized (tmp=%s persist=%s)", g_cache_dir, g_persist_dir);
}

static void applinks_shutdown(void) {
    pthread_t join_tid;
    bool do_join = false;
    char tmp_dir[256];
    uint32_t pub_gen = 0;

    if (!hook_process_is_dio_manager()) return;
    ensure_cond_init();
    bus_off(CMD_APPLINKS_REFRESH);
    coverart_set_typed_file_cb(NULL, NULL);

    pthread_mutex_lock(&g_lock);
    g_runtime_active = false;
    g_worker_shutdown = true;
    g_inflight_done = true;
    g_retry_start = false;
    g_pending_cat_dirty = false;
    g_purge_tmp_dirty = false;
    memset(&g_catalog, 0, sizeof(g_catalog));
    discard_save_queue_locked();
    pub_gen = ++g_catalog_pub_gen;
    snprintf(tmp_dir, sizeof(tmp_dir), "%s", g_cache_dir);
    pthread_cond_broadcast(&g_cond);
    if (g_worker_started) {
        struct timespec dl;
        deadline_after_ms(&dl, ICON_DRAIN_WAIT_MS);
        while (!g_worker_exited) {
            if (pthread_cond_timedwait(&g_cond, &g_lock, &dl) == ETIMEDOUT) break;
        }
        if (g_worker_exited) {
            join_tid = g_worker_thread;
            g_worker_started = false;
            do_join = true;
        }
    }
    discard_save_queue_locked();
    pthread_mutex_unlock(&g_lock);

    if (do_join) pthread_join(join_tid, NULL);

    /* Production disconnects tear down dio_manager via HOOK_EVENT_SHUTDOWN -> applinks_shutdown().
     * Clear sticky catalog and synchronously purge flat /tmp/carplay_icon_* files now. */
    publish_empty_catalog(0, pub_gen);
    purge_tmp_icons(tmp_dir);
}

int applinks_get_state(void) {
    int st;
    pthread_mutex_lock(&g_lock);
    st = g_catalog.state_known ? (int)g_catalog.state : -1;
    pthread_mutex_unlock(&g_lock);
    return st;
}

const hook_module_def_t applinks_module_def = {
    .name = "applinks",
    .priority = HOOK_PRIORITY_LOW,
    .msg_filter = applinks_msg_filter,
    .msg_filter_count = sizeof(applinks_msg_filter) / sizeof(applinks_msg_filter[0]),
    .on_message = applinks_on_message,
    .on_identify = applinks_on_identify,
    .on_state = applinks_on_state,
    .on_init = applinks_init,
    .on_shutdown = applinks_shutdown,
};
