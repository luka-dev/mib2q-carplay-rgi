/*
 * Media Navigation Hook - Resolve the "media:" console-key sentinel to the
 * active Now Playing audio app's CarPlay URL (falling back to "nowplaying:").
 *
 * RADIO (button model 119) sends "nowplaying:" -> CarPlay Now Playing screen.
 * MEDIA (button model 114) sends "media:"      -> rewritten here in
 * AirPlayReceiverSessionRequestUI to the active PlaybackAppBundleID's URL
 * scheme or Universal Link (captured from iAP2 0x5001 Group 1 Attr 0x0010),
 * opening the active player's app window (library/tabs) without enabling iOS
 * Enhanced Integration.  When no player is known or the bundle ID is not in
 * the table, "media:" falls back to "nowplaying:".
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */

#ifndef CARPLAY_MEDIA_NAV_HOOK_H
#define CARPLAY_MEDIA_NAV_HOOK_H

#include "../framework/hook_framework.h"

#define MEDIA_NAV_SENTINEL_URL  "media:"
#define MEDIA_NAV_FALLBACK_URL  "nowplaying:"
#define MEDIA_NAV_BUNDLE_MAX    128

/* Resolve an iOS PlaybackAppBundleID (case-insensitive) to a CarPlay requestUI URL.
 * Returns MEDIA_NAV_FALLBACK_URL ("nowplaying:") when bundle_id is NULL, empty, or unknown. */
const char *media_nav_resolve_url(const char *bundle_id);

/* Resolve an iOS bundle ID (case-insensitive) to a verified CarPlay requestUI URL
 * that works without Enhanced Integration (DashBoard built-in scheme, custom URL
 * scheme, or AASA-verified Universal Link). When allow_category_fallback is 0,
 * category-ambiguous schemes (e.g. com.apple.Maps -> maps:) are omitted so a
 * startup-race request before 0xAD01 cannot divert Apple Maps to another nav app.
 * Returns NULL when no matching non-EI URL is known (never falls back to "nowplaying:"). */
const char *media_nav_resolve_app_fallback_url(const char *bundle_id,
                                               int allow_category_fallback);

/* Extract PlaybackAppBundleID (Group 1, Attr 0x0010) from an incoming iAP2 0x5001
 * (NowPlayingUpdate) payload. Writes NUL-terminated string into out[out_cap].
 * Returns 1 if a non-empty bundle ID was extracted, 0 otherwise. */
int media_nav_extract_bundle_id(const uint8_t *payload, size_t payload_len,
                                char *out, size_t out_cap);

/* Thread-safe active bundle ID accessors (set ignores NULL/empty; clear resets). */
void media_nav_set_bundle_id(const char *bundle_id);
void media_nav_get_bundle_id(char *out, size_t out_cap);
void media_nav_clear_bundle_id(void);

/* What kind of app a bundle ID is (case-insensitive); part of EVT_PLAYBACK_APP. */
#define MEDIA_APP_UNKNOWN   0   /* no bundle ID */
#define MEDIA_APP_AUDIO     1   /* in the table of CarPlay audio apps */
#define MEDIA_APP_MESSAGES  2   /* plays voice messages, memos or voicemail */
#define MEDIA_APP_OTHER     3
int media_nav_app_kind(const char *bundle_id);

extern const hook_module_def_t media_nav_module_def;

#endif /* CARPLAY_MEDIA_NAV_HOOK_H */
