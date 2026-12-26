/*
 * Destination Information Hook Module (iAP2 0x10DA..0x10DD)
 *
 * Enables Apple Maps "Share to External Maps" ("Audi") over iAP2 Destination
 * Information, parses incoming 0x10DB DestinationInformation frames, replies
 * immediately with 0x10DD DestinationInformationStatus, and forwards the
 * coordinates and display name to the Java HMI over CarplayBus (EVT_DESTINATION).
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */

#ifndef CARPLAY_DEST_HOOK_H
#define CARPLAY_DEST_HOOK_H

#include "../framework/hook_framework.h"

#define DEST_UID_MAX    128
#define DEST_NAME_MAX   256

/* DestinationInformation (0x10DB) coordinate group TLV IDs */
#define DEST_TLV_CENTER_COORD  0x0002
#define DEST_TLV_ENTRY_POINT   0x0004

/* Parsed DestinationInformation (0x10DB) payload. */
typedef struct {
    char     uid[DEST_UID_MAX];
    char     name[DEST_NAME_MAX];
    double   latitude;
    double   longitude;
    uint16_t coord_tlv_id;  /* DEST_TLV_CENTER_COORD (2) or DEST_TLV_ENTRY_POINT (4) */
    bool     has_uid;
    bool     has_name;
    bool     has_coords;
} dest_info_t;

/* Pure helpers exposed for host unit tests (tests/dest_hook_test.c). */

/* Parse an iAP2 DestinationInformation (0x10DB) payload (after the 6-byte
 * frame header).  Returns true when valid WGS84 coordinates were decoded. */
bool dest_parse_info(const uint8_t* payload, size_t len, dest_info_t* out);

/* Build an iAP2 DestinationInformationStatus (0x10DD) payload into `out`.
 * `success` emits ParametersSuccessfullyUsed (TLV 0x0002) containing a 0-byte
 * void sub-TLV for `used_param_id` (0x0002 CenterCoordinate or 0x0004 EntryPoint)
 * and omits FailureOccurred (TLV 0x0001).  Failure emits TLV 0x0001 plus an
 * empty TLV 0x0002 group so iOS accessoryd allocates a non-nil supportedParams
 * array.  Returns payload byte count, or 0 on overflow. */
size_t dest_build_status(uint8_t* out, size_t out_max, const char* uid,
                         bool success, uint16_t used_param_id);

/* Ensure Identify (`buf`, `len`, capacity `max_len`) carries a
 * VehicleInformationComponent (TLV 20) with MapsDisplayName (sub-TLV 8) and
 * DisplayName (sub-TLV 6, added only if absent).
 * Returns the new Identify length, or `len` unchanged if already present or if
 * `max_len` is too small (in which case `*needed` receives the required size). */
size_t dest_patch_identify_buf_names(uint8_t* buf, size_t len, size_t max_len,
                                     const char* vehicle_display_name,
                                     const char* maps_display_name, size_t* needed);
size_t dest_patch_identify_buf(uint8_t* buf, size_t len, size_t max_len,
                               const char* maps_display_name, size_t* needed);

extern const hook_module_def_t dest_module_def;

#endif /* CARPLAY_DEST_HOOK_H */
