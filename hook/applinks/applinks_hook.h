/*
 * CarPlay AppLinks Hook Module
 *
 * Queries installed CarPlay apps via iAP2 StartAppLinks (0xAD00) /
 * AppLinksUpdate (0xAD01) with max=0 (no 32-app cap), fetches missing or
 * hash-changed app icons via RequestAppLinksIcons (0xAD03) / AppLinksAppIcon
 * (0xAD04) + FileTransfer setup_type=8, caches icons persistently on disk,
 * and publishes updates to Java over CarplayBus (EVT_APPLINKS_CATALOG /
 * EVT_APPLINKS_ICON).
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */

#ifndef APPLINKS_HOOK_H
#define APPLINKS_HOOK_H

#include "../framework/hook_framework.h"

#define APPLINKS_MAX_APPS        256
#define APPLINKS_MAX_BUNDLE      128
#define APPLINKS_MAX_NAME        128
#define APPLINKS_MAX_HASH        32
#define APPLINKS_DEFAULT_ICON_PX 120u
#define APPLINKS_TMP_DEFAULT     "/tmp"
#define APPLINKS_TMP_PREFIX      "carplay_icon_"
#define APPLINKS_PERSIST_DEFAULT "/mnt/persist/carplay/applinks"
#define APPLINKS_CACHE_DEFAULT   APPLINKS_TMP_DEFAULT

typedef struct {
    uint16_t index;
    uint16_t category;
    char     bundle[APPLINKS_MAX_BUNDLE];
    char     name[APPLINKS_MAX_NAME];
    uint8_t  hash[APPLINKS_MAX_HASH];
    uint8_t  hash_len;
    bool     present;
} applinks_app_t;

typedef struct {
    uint8_t        state;          /* 0=unknown, 1=unavailable, 2=available */
    bool           state_known;
    bool           complete;
    bool           assembling;
    uint16_t       total;
    uint16_t       received;
    applinks_app_t apps[APPLINKS_MAX_APPS];
    applinks_app_t stage[APPLINKS_MAX_APPS];
    uint16_t       stage_total;
    uint16_t       stage_received;
    uint16_t       stage_skipped;
} applinks_catalog_t;

typedef struct {
    char     bundle[APPLINKS_MAX_BUNDLE];
    uint8_t  status;               /* 1 = ok/started, 0 = unavailable */
    bool     has_ft_id;
    uint8_t  ft_id;
    uint8_t  hash[APPLINKS_MAX_HASH];
    uint8_t  hash_len;
} applinks_icon_rsp_t;

extern const hook_module_def_t applinks_module_def;

/* Pure protocol helpers (unit-testable on host) */
size_t applinks_build_start(uint8_t* out, size_t out_max, uint16_t max_items, uint16_t icon_size);
size_t applinks_build_stop(uint8_t* out, size_t out_max);
size_t applinks_build_request_icon(uint8_t* out, size_t out_max, const char* bundle_id);

bool applinks_parse_update(applinks_catalog_t* cat, const uint8_t* payload, size_t payload_len,
                           bool* completed_out);
bool applinks_parse_app_icon_rsp(const uint8_t* payload, size_t payload_len,
                                 applinks_icon_rsp_t* out_rsp);
bool applinks_extract_setup_bundle(const uint8_t* meta, size_t meta_len,
                                   char* out_bundle, size_t out_cap);

bool applinks_sanitize_bundle(const char* raw, size_t raw_len, char* out, size_t cap);
void applinks_hash_to_hex(const uint8_t* hash, size_t len, char* out, size_t out_cap);

/* Test/config seams for transient (/tmp) and persistent (/mnt/persist) icon directories. */
void applinks_set_cache_dir(const char* dir);
void applinks_set_persist_dir(const char* dir);

/* Thread-safe accessor for current iAP2 AppLinks catalog state:
 * -1 = unknown (no 0xAD01 received yet in current session),
 *  0 = disabled/not enabled, 1 = unavailable, 2 = available. */
int applinks_get_state(void);

#endif /* APPLINKS_HOOK_H */
