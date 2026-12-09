/*
 * CarPlay Telephony Hook Module
 *
 * Recents and favorites for the cluster telephone tab (iAP2 Communications
 * ListUpdates), signal/carrier from the stock CommunicationsUpdate, and the
 * hold and microphone mute commands.  Call state itself needs no
 * hook: stock DSICarplay.updateCallState already reaches Java.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */

#ifndef TEL_HOOK_H
#define TEL_HOOK_H

#include "../framework/hook_framework.h"

extern const hook_module_def_t tel_module_def;

/* Exposed for tests: builders and the ListUpdate parser are pure. */
size_t tel_build_start_list_updates(uint8_t* out, size_t out_max,
                                    uint16_t recents_max, uint16_t favorites_max);
/* HoldStatusUpdate / MuteStatusUpdate body: one bool status param. */
size_t tel_build_status(uint8_t* out, size_t out_max, bool on);

#define TEL_LIST_MAX      20
#define TEL_TEXT_MAX      128

typedef struct {
    uint16_t index;
    char a[TEL_TEXT_MAX];       /* param 1: RemoteID (number) */
    char b[TEL_TEXT_MAX];       /* param 2: DisplayName */
    char label[TEL_TEXT_MAX];   /* param 3: Label (e.g. "mobile", "home", "work") */
    char adb_id[TEL_TEXT_MAX];  /* param 4: AddressBookID */
    uint8_t service;            /* param 5: 1 phone, 2 FaceTime audio, 3 FaceTime video, 0 other */
    uint8_t type;               /* recents only: 1 incoming, 2 outgoing, 3 missed */
    uint64_t timestamp;         /* recents only: UnixTimestamp */
    uint32_t duration;          /* recents only: Duration (seconds, u32) */
    uint8_t occurrences;        /* recents only: combined calls, 0 = not sent */
} tel_entry_t;

typedef struct {
    bool count_set;             /* header param 2/7 present in this message */
    uint16_t count;
    size_t n;                   /* entries carried by this message (update) or list length (merged) */
    tel_entry_t e[TEL_LIST_MAX];
} tel_list_t;

typedef struct {
    tel_list_t recents, favorites;
} tel_lists_t;

/* Parses one 0x4171 ListUpdate payload (after the 6-byte message header).
 * Returns false on a malformed TLV chain. */
bool tel_parse_list_update(const uint8_t* payload, size_t len, tel_lists_t* out);

/* Folds one parsed message into the running lists.  iOS sends the whole capped
 * list on every change, split by size: the first message carries the count,
 * follow-ups only entries with their absolute index (accessoryd
 * CoreAccessories_18 ~7380-7420).  A count sets the length; an entry lands at
 * its index. */
void tel_merge_lists(tel_lists_t* last, const tel_lists_t* upd);

/* CommunicationsUpdate 0x4158, read-only (stock subscribes with params 0,1,2,4,5).
 * iOS 26.1 CoreAccessories_18: 0 SignalStrength u8 (0..5), 1 RegistrationStatus u8
 * (0 unknown, 1 not registered, 2 searching, 3 denied, 4 home, 5 roaming, 6 emergency
 * only), 2 AirplaneMode bool, 4 CarrierName string. */
typedef struct {
    bool has_signal, has_registration, has_airplane, has_carrier;
    uint8_t signal, registration;
    bool airplane;
    char carrier[TEL_TEXT_MAX];
} tel_comm_t;

bool tel_parse_comm_update(const uint8_t* payload, size_t len, tel_comm_t* out);
/* Updates only the params present in upd. */
void tel_merge_comm(tel_comm_t* last, const tel_comm_t* upd);

/* PowerUpdate 0xAE01 (MFi R32 95.15.2): BatteryChargingState param 5 (enum: 0 disabled,
 * 1 charging, 2 charged) and BatteryChargeLevel param 6 (uint16, 0-100).  Read-only. */
typedef struct {
    bool has_level, has_state;
    uint16_t level;
    uint8_t state;
} tel_power_t;

bool tel_parse_power_update(const uint8_t* payload, size_t len, tel_power_t* out);
void tel_merge_power(tel_power_t* last, const tel_power_t* upd);

/* Stock's StartPowerUpdates 0xAE00 payload plus the BatteryChargingState (5) and
 * BatteryChargeLevel (6) requests it lacks, every stock param kept.  Returns 0 when
 * stock already asks for both (nothing to add), on a malformed payload or overflow. */
size_t tel_build_power_union(const uint8_t* stock, size_t stock_len, uint8_t* out, size_t out_max);

/* CallStateUpdate 0x4155 (iAP2 R29 Communications): live call table published as
 * EVT_TEL_CALLS so wireless CarPlay (where stock DSICarplay.updateCallState is not
 * populated over Wi-Fi) shows incoming/active/held calls on the cluster.
 * Status is mapped to stock DSICarplay CallState values: 0 disconnected, 1 active,
 * 2 holding, 3 connecting (sending/ringing/connecting).  Direction TLV 3 uses
 * iAP2 R29 Table 97-48 (0 unknown, 1 incoming, 2 outgoing) and is mapped to
 * DSICarplay CallDirection (0 incoming, 1 outgoing). */
#define TEL_CALLS_MAX     7

typedef struct {
    bool has_id, has_num, has_name, has_status, has_direction;
    bool has_label, has_conferenced, has_disconnect_reason;
    char id[TEL_TEXT_MAX];      /* param 4: CallUUID */
    char num[TEL_TEXT_MAX];     /* param 0: RemoteID */
    char name[TEL_TEXT_MAX];    /* param 1: DisplayName */
    char label[TEL_TEXT_MAX];   /* param 7: Label */
    uint8_t status;             /* mapped DSI status: 0..3 */
    uint8_t direction;          /* 0 incoming, 1 outgoing */
    bool conferenced;           /* param 9: IsConferenced */
    uint8_t disconnect_reason;  /* param 11: DisconnectReason */
} tel_call_t;

#define TEL_RECENT_REMOVED_MAX 4

typedef struct {
    char id[TEL_TEXT_MAX];
    char num[TEL_TEXT_MAX];
} tel_removed_key_t;

typedef struct {
    size_t n;
    tel_call_t e[TEL_CALLS_MAX];
    size_t removed_head;
    tel_removed_key_t removed[TEL_RECENT_REMOVED_MAX];
    bool has_last_disconnect_reason;
    uint8_t last_disconnect_reason;
} tel_calls_t;

bool tel_parse_call_state_update(const uint8_t* payload, size_t len, tel_call_t* out);
void tel_merge_call_state(tel_calls_t* calls, const tel_call_t* upd);

#endif /* TEL_HOOK_H */
