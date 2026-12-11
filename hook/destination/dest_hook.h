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

/* Parsed DestinationInformation (0x10DB) payload. */
typedef struct {
    char   uid[DEST_UID_MAX];
    char   name[DEST_NAME_MAX];
    double latitude;
    double longitude;
    bool   has_uid;
    bool   has_name;
    bool   has_coords;
} dest_info_t;

/* Pure helpers exposed for host unit tests (tests/dest_hook_test.c). */

/* Parse an iAP2 DestinationInformation (0x10DB) payload (after the 6-byte
 * frame header).  Returns true when valid WGS84 coordinates were decoded. */
bool dest_parse_info(const uint8_t* payload, size_t len, dest_info_t* out);

/* Build an iAP2 DestinationInformationStatus (0x10DD) payload into `out`.
 * `success` emits ParametersSuccessfullyUsed (TLV 0x0001); failure emits
 * FailureOccurred (TLV 0x0002).  Returns payload byte count, or 0 on overflow. */
size_t dest_build_status(uint8_t* out, size_t out_max, const char* uid, bool success);

/* Ensure Identify (`buf`, `len`, capacity `max_len`) carries a
 * VehicleInformationComponent (TLV 20) with MapsDisplayName (sub-TLV 6).
 * Returns the new Identify length, or `len` unchanged if already present or if
 * `max_len` is too small (in which case `*needed` receives the required size). */
size_t dest_patch_identify_buf(uint8_t* buf, size_t len, size_t max_len,
                               const char* maps_display_name, size_t* needed);

extern const hook_module_def_t dest_module_def;

#endif /* CARPLAY_DEST_HOOK_H */
