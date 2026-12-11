/*
 * CarPlay Telephony Hook Module - see tel_hook.h.
 *
 * Wire formats: StartListUpdates 0x4170 and ListUpdate 0x4171 as Cinemo builds
 * and parses them (libNmeVfs.so MU1316 @0xFBA50 / @0xF9880, recents entry
 * @0xF7F70), byte-identical to xPaiiN's car-verified request and captures
 * (tests/tel_hook_test.c).  HoldStatusUpdate 0x415F and MuteStatusUpdate
 * 0x4160 carry the status as param 0: iOS accessoryd reads only param 0 and
 * drops the message without it (iOS 27 __holdStatusUpdateHandler /
 * __muteStatusUpdateHandler).  Cinemo's unused builders @0xFB3C4 / @0xFA834 put
 * it in param 1, which iOS ignores.  Under CarPlay iOS caps each list at 12.  Stock dio_manager never calls any of them; the hook sends
 * them as extra messages through the stock SendIAP2 worker and never replaces
 * a stock message.
 *
 * If iOS rejects 0x4170 in Identify, Cinemo drops it from the identification
 * pool by itself (OnIdentificationRejected @0xE438C) and the subscription below
 * simply gets no answer.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */

#include "tel_hook.h"

#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>

DEFINE_LOG_MODULE(TELEPHONY);

#define MSG_START_CALL_STATE    0x4154  /* stock subscription = link is up */
#define MSG_CALL_STATE_UPDATE   0x4155  /* live call state (wireless VC calls) */
#define MSG_COMM_UPDATE         0x4158  /* stock subscription, read-only here */
#define MSG_ACCEPT_CALL         0x415B
#define MSG_END_CALL            0x415C
#define MSG_SWAP_CALLS          0x415D
#define MSG_HOLD_STATUS_UPDATE  0x415F
#define MSG_MUTE_STATUS_UPDATE  0x4160
#define MSG_START_LIST_UPDATES  0x4170
#define MSG_LIST_UPDATE         0x4171
#define MSG_START_POWER_UPDATES 0xAE00  /* stock subscription, extended once */
#define MSG_POWER_UPDATE        0xAE01  /* stock receives it, read-only here */
#define POWER_CHARGING_STATE    5
#define POWER_CHARGE_LEVEL      6

/* CMD_TEL actions (Java -> hook), payload [u8 action][args]. */
#define TEL_CMD_MUTE            1       /* [u8 on] */
#define TEL_CMD_HOLD            2       /* [u8 on] */
#define TEL_CMD_ACCEPT          3       /* [u8 action]: 0 accept / hold-and-accept */
#define TEL_CMD_END             4       /* [u8 action]: 0 end, 1 end all */
#define TEL_CMD_SWAP            5       /* [u8 ignored]: SwapCalls has no params */

static const uint16_t tel_msg_filter[] = { MSG_START_CALL_STATE, MSG_CALL_STATE_UPDATE,
                                           MSG_COMM_UPDATE, MSG_LIST_UPDATE,
                                           MSG_START_POWER_UPDATES, MSG_POWER_UPDATE };

static pthread_mutex_t tel_lock = PTHREAD_MUTEX_INITIALIZER;
static bool tel_lists_requested;        /* once per Identify cycle */
static bool tel_power_requested;        /* once per Identify cycle */
/* Extended StartPowerUpdates waiting for the phone's first PowerUpdate after stock's own. */
static uint8_t tel_power_union[96];
static size_t tel_power_union_len;
static bool tel_battery_enabled;        /* IAP2_PHONE_BATTERY, read at init */
static int tel_power_last_level = -1;
static int tel_power_last_state = -1;
static unsigned tel_power_seen;

/* On by value: unset, "", 0, off, false, no = off (an exported "0" means off). */
static bool tel_env_on(const char* name, bool def) {
    const char* v = getenv(name);
    if (!v) return def;
    return !(!*v || !strcmp(v, "0") || !strcmp(v, "off") || !strcmp(v, "false") || !strcmp(v, "no"));
}

/* ---------------- builders ---------------- */

static size_t put_tlv(uint8_t* out, size_t max, size_t off, uint16_t id,
                      const void* v, size_t n) {
    size_t w;
    if (off >= max) return 0;
    w = iap2_build_tlv(out + off, max - off, id, (const uint8_t*)v, n);
    return w ? off + w : 0;
}

size_t tel_build_start_list_updates(uint8_t* out, size_t out_max,
                                    uint16_t recents_max, uint16_t favorites_max) {
    /* Every property, exactly as the car-verified MST2 request asks. */
    static const uint8_t recent_props[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 };
    static const uint8_t favorite_props[] = { 0, 1, 2, 3, 4, 5 };
    uint8_t grp[64];
    uint8_t be[2];
    uint8_t one = 1;
    size_t g = 0, off = 0, i;

    for (i = 0; i < sizeof(recent_props); i++)
        if (!(g = put_tlv(grp, sizeof(grp), g, recent_props[i], NULL, 0))) return 0;
    if (!(off = put_tlv(out, out_max, 0, 1, grp, g))) return 0;
    be[0] = (uint8_t)(recents_max >> 8); be[1] = (uint8_t)recents_max;
    if (!(off = put_tlv(out, out_max, off, 3, be, 2))) return 0;
    if (!(off = put_tlv(out, out_max, off, 4, &one, 1))) return 0;      /* combine */

    g = 0;
    for (i = 0; i < sizeof(favorite_props); i++)
        if (!(g = put_tlv(grp, sizeof(grp), g, favorite_props[i], NULL, 0))) return 0;
    if (!(off = put_tlv(out, out_max, off, 6, grp, g))) return 0;
    be[0] = (uint8_t)(favorites_max >> 8); be[1] = (uint8_t)favorites_max;
    return put_tlv(out, out_max, off, 8, be, 2);
}

size_t tel_build_status(uint8_t* out, size_t out_max, bool on) {
    uint8_t v = on ? 1 : 0;
    return put_tlv(out, out_max, 0, 0, &v, 1);
}

/* ---------------- parser ---------------- */

static size_t utf8_scalar_len(const uint8_t* src, size_t remaining) {
    uint8_t lead = src[0];
    if (lead < 0x80) return lead ? 1 : 0;
    if (lead < 0xc2 || lead > 0xf4) return 0;
    size_t width = lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
    if (width > remaining) return 0;
    uint8_t second = src[1];
    if ((lead == 0xe0 && second < 0xa0) || (lead == 0xed && second >= 0xa0) ||
        (lead == 0xf0 && second < 0x90) || (lead == 0xf4 && second >= 0x90))
        return 0;
    for (size_t i = 1; i < width; i++)
        if ((src[i] & 0xc0) != 0x80) return 0;
    return width;
}

static void copy_str(char* dst, const iap2_tlv_t* t) {
    size_t limit = t->value_len < TEL_TEXT_MAX ? t->value_len : TEL_TEXT_MAX - 1;
    size_t n = 0;
    /* A partial or malformed scalar can make J9 discard the rest of the text frame. */
    while (n < limit) {
        uint8_t b = t->value[n];
        if (!b) break;
        size_t width = utf8_scalar_len(t->value + n, limit - n);
        if (!width) break;
        if (width == 1 && (b < 32 || b == 127)) {
            dst[n] = ' ';
        } else {
            memcpy(dst + n, t->value + n, width);
        }
        n += width;
    }
    dst[n] = 0;
}

static uint64_t be_n(const uint8_t* p, size_t n) {
    uint64_t v = 0;
    while (n--) v = (v << 8) | *p++;
    return v;
}

static void parse_entry(const uint8_t* p, size_t len, tel_entry_t* e) {
    iap2_tlv_t t;
    size_t off = 0;
    memset(e, 0, sizeof(*e));
    while (off < len && iap2_parse_tlv(p + off, len - off, &t)) {
        switch (t.id) {
            case 0: if (t.value_len == 2) e->index = (uint16_t)be_n(t.value, 2); break;
            case 1: copy_str(e->a, &t); break;
            case 2: copy_str(e->b, &t); break;
            case 3: copy_str(e->label, &t); break;
            case 4: copy_str(e->adb_id, &t); break;
            case 5: if (t.value_len == 1) e->service = t.value[0]; break;
            case 6: if (t.value_len == 1) e->type = t.value[0]; break;
            case 7: if (t.value_len == 8) e->timestamp = be_n(t.value, 8); break;
            case 8: if (t.value_len == 4) e->duration = (uint32_t)be_n(t.value, 4); break;
            case 9: if (t.value_len == 1) e->occurrences = t.value[0]; break;
            default: break;
        }
        off += t.len;
    }
}

static void add_entry(tel_list_t* l, const iap2_tlv_t* t) {
    if (l->n < TEL_LIST_MAX) parse_entry(t->value, t->value_len, &l->e[l->n++]);
}

static void set_count(tel_list_t* l, const iap2_tlv_t* t) {
    if (t->value_len != 2) return;
    l->count_set = true;
    l->count = (uint16_t)be_n(t->value, 2);
}

bool tel_parse_list_update(const uint8_t* payload, size_t len, tel_lists_t* out) {
    iap2_tlv_t t;
    size_t off = 0;
    memset(out, 0, sizeof(*out));
    if (!payload) return false;
    while (off < len && iap2_parse_tlv(payload + off, len - off, &t)) {
        switch (t.id) {
            case 1: add_entry(&out->recents, &t); break;
            case 2: set_count(&out->recents, &t); break;
            case 6: add_entry(&out->favorites, &t); break;
            case 7: set_count(&out->favorites, &t); break;
            default: break;                     /* 0/5 availability: implied by the count */
        }
        off += t.len;
    }
    return off == len;
}

static void merge_list(tel_list_t* last, const tel_list_t* upd) {
    size_t i;
    if (upd->count_set) last->n = upd->count < TEL_LIST_MAX ? upd->count : TEL_LIST_MAX;
    for (i = 0; i < upd->n; i++) {
        size_t at = upd->e[i].index;
        if (at >= TEL_LIST_MAX) continue;
        last->e[at] = upd->e[i];
        if (last->n <= at) last->n = at + 1;
    }
}

void tel_merge_lists(tel_lists_t* last, const tel_lists_t* upd) {
    merge_list(&last->recents, &upd->recents);
    merge_list(&last->favorites, &upd->favorites);
}

bool tel_parse_comm_update(const uint8_t* payload, size_t len, tel_comm_t* out) {
    iap2_tlv_t t;
    size_t off = 0;
    memset(out, 0, sizeof(*out));
    if (!payload) return false;
    while (off < len && iap2_parse_tlv(payload + off, len - off, &t)) {
        switch (t.id) {
            case 0: if (t.value_len == 1) { out->has_signal = true; out->signal = t.value[0]; } break;
            case 1: if (t.value_len == 1) { out->has_registration = true; out->registration = t.value[0]; } break;
            case 2: if (t.value_len == 1) { out->has_airplane = true; out->airplane = t.value[0] != 0; } break;
            case 4: out->has_carrier = true; copy_str(out->carrier, &t); break;
            default: break;
        }
        off += t.len;
    }
    return off == len;
}

void tel_merge_comm(tel_comm_t* last, const tel_comm_t* upd) {
    if (upd->has_signal) { last->has_signal = true; last->signal = upd->signal; }
    if (upd->has_registration) { last->has_registration = true; last->registration = upd->registration; }
    if (upd->has_airplane) { last->has_airplane = true; last->airplane = upd->airplane; }
    if (upd->has_carrier) { last->has_carrier = true; memcpy(last->carrier, upd->carrier, sizeof(last->carrier)); }
}

bool tel_parse_power_update(const uint8_t* payload, size_t len, tel_power_t* out) {
    iap2_tlv_t t;
    size_t off = 0;
    memset(out, 0, sizeof(*out));
    if (!payload) return false;
    while (off < len && iap2_parse_tlv(payload + off, len - off, &t)) {
        if (t.id == POWER_CHARGE_LEVEL && t.value_len == 2) {
            uint16_t v = (uint16_t)be_n(t.value, 2);
            out->has_level = true;
            out->level = v > 100 ? 100 : v;
        } else if (t.id == POWER_CHARGING_STATE && t.value_len == 1) {
            out->has_state = true;
            out->state = t.value[0];
        }
        off += t.len;
    }
    return off == len;
}

void tel_merge_power(tel_power_t* last, const tel_power_t* upd) {
    if (upd->has_level) { last->has_level = true; last->level = upd->level; }
    if (upd->has_state) { last->has_state = true; last->state = upd->state; }
}

size_t tel_build_power_union(const uint8_t* stock, size_t stock_len, uint8_t* out, size_t out_max) {
    iap2_tlv_t t;
    size_t off = 0;
    bool has_state = false, has_level = false;
    while (stock && off < stock_len && iap2_parse_tlv(stock + off, stock_len - off, &t)) {
        if (t.id == POWER_CHARGING_STATE) has_state = true;
        if (t.id == POWER_CHARGE_LEVEL) has_level = true;
        off += t.len;
    }
    if (off != stock_len || (has_state && has_level) || stock_len > out_max) return 0;
    if (stock_len) memcpy(out, stock, stock_len);
    off = stock_len;
    if (!has_state && !(off = put_tlv(out, out_max, off, POWER_CHARGING_STATE, NULL, 0))) return 0;
    if (!has_level && !(off = put_tlv(out, out_max, off, POWER_CHARGE_LEVEL, NULL, 0))) return 0;
    return off;
}

static uint8_t map_iap2_call_status(uint8_t s) {
    switch (s) {
        case 4: return 1;               /* Active -> DSI_ACTIVE */
        case 5: return 2;               /* Held -> DSI_HOLDING */
        case 1:                         /* Sending/Dialing */
        case 2:                         /* Ringing */
        case 3: return 3;               /* Connecting -> DSI_CONNECTING */
        case 0:                         /* Disconnected */
        case 6:                         /* Disconnecting */
        default: return 0;              /* DSI_DISCONNECTED */
    }
}

bool tel_parse_call_state_update(const uint8_t* payload, size_t len, tel_call_t* out) {
    iap2_tlv_t t;
    size_t off = 0;
    uint8_t raw_status = 0;
    memset(out, 0, sizeof(*out));
    if (!payload) return false;
    while (off < len && iap2_parse_tlv(payload + off, len - off, &t)) {
        switch (t.id) {
            case 0: out->has_num = true; copy_str(out->num, &t); break;
            case 1: out->has_name = true; copy_str(out->name, &t); break;
            case 2:
                if (t.value_len == 1) {
                    raw_status = t.value[0];
                    out->has_status = true;
                    out->status = map_iap2_call_status(raw_status);
                }
                break;
            case 3:
                if (t.value_len == 1) {
                    /* iAP2 R29 Table 97-48 CallStateUpdateDirection:
                     * 0 = Unknown, 1 = Incoming, 2 = Outgoing.
                     * Map to DSICarplay CALLDIRECTION_*: 0 = Incoming, 1 = Outgoing;
                     * leave Unknown (0) unset so Status fallback or prior state applies. */
                    if (t.value[0] == 1) {
                        out->has_direction = true;
                        out->direction = 0;
                    } else if (t.value[0] == 2) {
                        out->has_direction = true;
                        out->direction = 1;
                    }
                }
                break;
            case 4: out->has_id = true; copy_str(out->id, &t); break;
            case 7: out->has_label = true; copy_str(out->label, &t); break;
            case 9:
                if (t.value_len == 1) {
                    out->has_conferenced = true;
                    out->conferenced = t.value[0] != 0;
                }
                break;
            case 11:
                if (t.value_len == 1) {
                    out->has_disconnect_reason = true;
                    out->disconnect_reason = t.value[0];
                }
                break;
            default: break;
        }
        off += t.len;
    }
    if (off != len) return false;
    if (!out->has_direction && out->has_status) {
        if (raw_status == 2) { out->has_direction = true; out->direction = 0; }
        else if (raw_status == 1) { out->has_direction = true; out->direction = 1; }
    }
    return true;
}

static bool tel_was_recently_removed(const tel_calls_t* calls, const char* id, const char* num) {
    size_t i;
    for (i = 0; i < TEL_RECENT_REMOVED_MAX; i++) {
        if (id[0] && calls->removed[i].id[0] && strcmp(calls->removed[i].id, id) == 0) return true;
        if ((!id[0] || !calls->removed[i].id[0]) && num[0] && calls->removed[i].num[0] &&
            strcmp(calls->removed[i].num, num) == 0) return true;
    }
    return false;
}

static void tel_record_removed(tel_calls_t* calls, const char* id, const char* num) {
    size_t slot;
    if (!id[0] && !num[0]) return;
    slot = calls->removed_head % TEL_RECENT_REMOVED_MAX;
    calls->removed_head = (slot + 1) % TEL_RECENT_REMOVED_MAX;
    memset(&calls->removed[slot], 0, sizeof(calls->removed[slot]));
    if (id[0]) {
        strncpy(calls->removed[slot].id, id, sizeof(calls->removed[slot].id) - 1);
    }
    if (num[0]) {
        strncpy(calls->removed[slot].num, num, sizeof(calls->removed[slot].num) - 1);
    }
}

static void tel_clear_removed(tel_calls_t* calls, const char* id, const char* num) {
    size_t i;
    for (i = 0; i < TEL_RECENT_REMOVED_MAX; i++) {
        if ((id[0] && calls->removed[i].id[0] && strcmp(calls->removed[i].id, id) == 0) ||
            ((!id[0] || !calls->removed[i].id[0]) && num[0] && calls->removed[i].num[0] &&
             strcmp(calls->removed[i].num, num) == 0)) {
            memset(&calls->removed[i], 0, sizeof(calls->removed[i]));
        }
    }
}

void tel_merge_call_state(tel_calls_t* calls, const tel_call_t* upd) {
    size_t i;
    int idx = -1;
    bool is_disc;
    if (!calls || !upd) return;
    is_disc = upd->has_status && upd->status == 0;
    if (upd->has_status && upd->status != 0 && (upd->id[0] || upd->num[0])) {
        tel_clear_removed(calls, upd->id, upd->num);
    }
    if (upd->id[0]) {
        for (i = 0; i < calls->n; i++) {
            if (calls->e[i].id[0] && strcmp(calls->e[i].id, upd->id) == 0) { idx = (int)i; break; }
        }
    }
    if (idx < 0 && upd->num[0]) {
        for (i = 0; i < calls->n; i++) {
            if ((!upd->id[0] || !calls->e[i].id[0]) && calls->e[i].num[0] &&
                strcmp(calls->e[i].num, upd->num) == 0) {
                idx = (int)i;
                break;
            }
        }
    }
    /* Match an earlier keyless+numberless VoIP/private call:
     * - When upd carries id/num: only adopt a connecting setup placeholder (status==3) or sole
     *   remaining call on disconnect (skipping duplicate Disconnecting->Disconnected frames for
     *   an already-removed call), never hijacking an already ACTIVE/HELD second call.
     * - When upd itself has neither id nor num: match an existing keyless+numberless slot with
     *   compatible direction (and matching name if both non-empty) so Ringing -> Active ->
     *   Disconnected updates in-place instead of duplicating slots. */
    if (idx < 0) {
        if (upd->id[0] || upd->num[0]) {
            if (!is_disc || !tel_was_recently_removed(calls, upd->id, upd->num)) {
                for (i = 0; i < calls->n; i++) {
                    if (!calls->e[i].id[0] && !calls->e[i].num[0] &&
                        (calls->e[i].status == 3 || (is_disc && calls->n == 1)) &&
                        (!upd->has_direction || !calls->e[i].has_direction ||
                         calls->e[i].direction == upd->direction)) {
                        idx = (int)i;
                        break;
                    }
                }
            }
        } else {
            for (i = 0; i < calls->n; i++) {
                if (!calls->e[i].id[0] && !calls->e[i].num[0] &&
                    (!upd->has_direction || !calls->e[i].has_direction ||
                     calls->e[i].direction == upd->direction) &&
                    (!upd->name[0] || !calls->e[i].name[0] ||
                     strcmp(calls->e[i].name, upd->name) == 0)) {
                    idx = (int)i;
                    break;
                }
            }
        }
    }
    if (is_disc) {
        bool matched_known = idx >= 0;
        char removed_id[TEL_TEXT_MAX] = {0};
        char removed_num[TEL_TEXT_MAX] = {0};
        if (upd->has_disconnect_reason) {
            calls->has_last_disconnect_reason = true;
            calls->last_disconnect_reason = upd->disconnect_reason;
        } else {
            calls->has_last_disconnect_reason = false;
        }
        if (idx >= 0) {
            if (calls->e[idx].id[0]) memcpy(removed_id, calls->e[idx].id, sizeof(removed_id));
            if (calls->e[idx].num[0]) memcpy(removed_num, calls->e[idx].num, sizeof(removed_num));
            for (i = (size_t)idx; i + 1 < calls->n; i++) calls->e[i] = calls->e[i + 1];
            calls->n--;
        }
        if (upd->num[0]) {
            for (i = 0; i < calls->n; ) {
                if (!calls->e[i].id[0] && strcmp(calls->e[i].num, upd->num) == 0) {
                    size_t j;
                    for (j = i; j + 1 < calls->n; j++) calls->e[j] = calls->e[j + 1];
                    calls->n--;
                    matched_known = true;
                } else {
                    i++;
                }
            }
        }
        if (matched_known) {
            const char* rec_id = upd->id[0] ? upd->id : removed_id;
            const char* rec_num = upd->num[0] ? upd->num : removed_num;
            tel_record_removed(calls, rec_id, rec_num);
        }
        /* Only fall back to pruning a keyless+numberless slot when the disconnect itself
         * carried neither id nor num (so keyed/numbered disconnects never bypass the
         * status==3 / n==1 guard above or delete an unrelated live keyless call). */
        if (!matched_known && !upd->id[0] && !upd->num[0]) {
            for (i = 0; i < calls->n; i++) {
                if (!calls->e[i].id[0] && !calls->e[i].num[0] &&
                    (!upd->has_direction || !calls->e[i].has_direction ||
                     calls->e[i].direction == upd->direction)) {
                    size_t j;
                    for (j = i; j + 1 < calls->n; j++) calls->e[j] = calls->e[j + 1];
                    calls->n--;
                    break;
                }
            }
        }
        return;
    }
    if (idx < 0) {
        if (!upd->has_status || upd->status == 0 || calls->n >= TEL_CALLS_MAX) return;
        idx = (int)calls->n++;
        memset(&calls->e[idx], 0, sizeof(calls->e[idx]));
    }
    if (upd->has_id && upd->id[0]) {
        calls->e[idx].has_id = true;
        memcpy(calls->e[idx].id, upd->id, sizeof(calls->e[idx].id));
    }
    if (upd->has_num && upd->num[0]) {
        calls->e[idx].has_num = true;
        memcpy(calls->e[idx].num, upd->num, sizeof(calls->e[idx].num));
    }
    if (upd->has_name) {
        calls->e[idx].has_name = true;
        memcpy(calls->e[idx].name, upd->name, sizeof(calls->e[idx].name));
    }
    if (upd->has_status) {
        calls->e[idx].has_status = true;
        calls->e[idx].status = upd->status;
    }
    if (upd->has_direction) {
        calls->e[idx].has_direction = true;
        calls->e[idx].direction = upd->direction;
    }
    if (upd->has_label) {
        calls->e[idx].has_label = true;
        memcpy(calls->e[idx].label, upd->label, sizeof(calls->e[idx].label));
    }
    if (upd->has_conferenced) {
        calls->e[idx].has_conferenced = true;
        calls->e[idx].conferenced = upd->conferenced;
    }
    calls->has_last_disconnect_reason = false;
    calls->last_disconnect_reason = 0;
}

/* ---------------- bus ---------------- */

static void add_list(bus_text_builder_t* b, const char* p, const tel_entry_t* e, size_t n,
                     bool recents) {
    char key[24];
    size_t i;
    snprintf(key, sizeof(key), "%s.n", p);
    bus_text_int(b, key, (int64_t)n);
    for (i = 0; i < n; i++) {
        snprintf(key, sizeof(key), "%s.%u.a", p, (unsigned)i); bus_text_str(b, key, e[i].a);
        snprintf(key, sizeof(key), "%s.%u.b", p, (unsigned)i); bus_text_str(b, key, e[i].b);
        if (e[i].label[0]) {
            snprintf(key, sizeof(key), "%s.%u.lbl", p, (unsigned)i); bus_text_str(b, key, e[i].label);
        }
        if (e[i].service) {
            snprintf(key, sizeof(key), "%s.%u.svc", p, (unsigned)i); bus_text_int(b, key, e[i].service);
        }
        if (recents) {
            snprintf(key, sizeof(key), "%s.%u.type", p, (unsigned)i); bus_text_int(b, key, e[i].type);
            snprintf(key, sizeof(key), "%s.%u.ts", p, (unsigned)i); bus_text_uint(b, key, e[i].timestamp);
            snprintf(key, sizeof(key), "%s.%u.occ", p, (unsigned)i); bus_text_int(b, key, e[i].occurrences);
            if (e[i].duration) {
                snprintf(key, sizeof(key), "%s.%u.dur", p, (unsigned)i); bus_text_uint(b, key, e[i].duration);
            }
        }
    }
}

/* Running lists; the sticky frame always carries both. */
static tel_lists_t tel_last;

#define TEL_LIST_PENDING_TIMEOUT_MS 500u

typedef struct {
    bool active;
    uint8_t target;
    uint32_t received_mask;
    uint64_t deadline_ms;
} tel_list_pending_t;

static tel_list_pending_t tel_pending_recents;
static tel_list_pending_t tel_pending_favorites;

static uint64_t tel_monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void update_list_pending(tel_list_pending_t* p, const tel_list_t* u, uint64_t now_ms) {
    uint32_t full_mask;
    size_t i;
    if (u->count_set) {
        p->target = (uint8_t)(u->count < TEL_LIST_MAX ? u->count : TEL_LIST_MAX);
        p->received_mask = 0;
        p->active = true;
        p->deadline_ms = now_ms + TEL_LIST_PENDING_TIMEOUT_MS;
    }
    if (!p->active) return;
    for (i = 0; i < u->n; i++) {
        if (u->e[i].index < p->target) {
            p->received_mask |= (1u << u->e[i].index);
        }
    }
    full_mask = p->target ? ((1u << p->target) - 1u) : 0u;
    if (p->received_mask == full_mask || (now_ms && now_ms >= p->deadline_ms)) {
        p->active = false;
    }
}

static void emit_lists_locked(void) {
    bus_text_builder_t b;
    if (bus_text_begin_heap(&b, "telephony", BUS_TEXT_BUILDER_DEFAULT_CAP * 8) == HOOK_OK) {
        add_list(&b, "r", tel_last.recents.e, tel_last.recents.n, true);
        add_list(&b, "f", tel_last.favorites.e, tel_last.favorites.n, false);
        bus_send_text(EVT_TEL_LISTS, BUS_FLAG_STICKY, &b);
    }
    LOG_INFO(LOG_MODULE, "lists: recents=%u favorites=%u",
             (unsigned)tel_last.recents.n, (unsigned)tel_last.favorites.n);
}

static void publish_lists(const tel_lists_t* upd) {
    uint64_t now_ms = tel_monotonic_ms();
    pthread_mutex_lock(&tel_lock);
    if (!upd) {
        memset(&tel_last, 0, sizeof(tel_last));
        memset(&tel_pending_recents, 0, sizeof(tel_pending_recents));
        memset(&tel_pending_favorites, 0, sizeof(tel_pending_favorites));
    } else {
        tel_merge_lists(&tel_last, upd);
        update_list_pending(&tel_pending_recents, &upd->recents, now_ms);
        update_list_pending(&tel_pending_favorites, &upd->favorites, now_ms);
        if (tel_pending_recents.active || tel_pending_favorites.active) {
            pthread_mutex_unlock(&tel_lock);
            return;
        }
    }
    emit_lists_locked();
    pthread_mutex_unlock(&tel_lock);
}

static void tel_periodic_tick(void) {
    uint64_t now_ms = tel_monotonic_ms();
    if (!now_ms) return;
    pthread_mutex_lock(&tel_lock);
    bool was_pending = tel_pending_recents.active || tel_pending_favorites.active;
    if (tel_pending_recents.active && now_ms >= tel_pending_recents.deadline_ms) {
        tel_pending_recents.active = false;
    }
    if (tel_pending_favorites.active && now_ms >= tel_pending_favorites.deadline_ms) {
        tel_pending_favorites.active = false;
    }
    if (was_pending && !tel_pending_recents.active && !tel_pending_favorites.active) {
        emit_lists_locked();
    }
    pthread_mutex_unlock(&tel_lock);
}

/* Running CommunicationsUpdate and PowerUpdate state; -1 = not reported yet. */
static tel_comm_t tel_comm;
static tel_power_t tel_power;

/* upd == NULL and pwr == NULL resets both (new Identify, disconnect, init). */
static void publish_comm(const tel_comm_t* upd, const tel_power_t* pwr) {
    bus_text_builder_t b;
    pthread_mutex_lock(&tel_lock);
    if (!upd && !pwr) {
        memset(&tel_comm, 0, sizeof(tel_comm));
        memset(&tel_power, 0, sizeof(tel_power));
    }
    if (upd) tel_merge_comm(&tel_comm, upd);
    if (pwr) tel_merge_power(&tel_power, pwr);
    if (bus_text_begin_heap(&b, "telephony_comm", BUS_TEXT_BUILDER_DEFAULT_CAP) == HOOK_OK) {
        bus_text_int(&b, "signal", tel_comm.has_signal ? tel_comm.signal : -1);
        bus_text_int(&b, "registration", tel_comm.has_registration ? tel_comm.registration : -1);
        bus_text_bool(&b, "airplane", tel_comm.airplane);
        bus_text_str(&b, "carrier", tel_comm.carrier);
        bus_text_int(&b, "battery", tel_power.has_level ? tel_power.level : -1);
        bus_text_int(&b, "charging", tel_power.has_state ? tel_power.state : -1);
        bus_send_text(EVT_TEL_COMM, BUS_FLAG_STICKY, &b);
    }
    pthread_mutex_unlock(&tel_lock);
}

/* Running CallStateUpdate (0x4155) table for wireless VC live calls. */
static tel_calls_t tel_calls;

static void publish_calls(const tel_call_t* upd) {
    bus_text_builder_t b;
    char key[24];
    size_t i;
    pthread_mutex_lock(&tel_lock);
    if (!upd) memset(&tel_calls, 0, sizeof(tel_calls));
    else tel_merge_call_state(&tel_calls, upd);
    if (bus_text_begin_heap(&b, "telephony_calls", BUS_TEXT_BUILDER_DEFAULT_CAP * 2) == HOOK_OK) {
        bus_text_int(&b, "c.n", (int64_t)tel_calls.n);
        if (tel_calls.has_last_disconnect_reason) {
            bus_text_int(&b, "disc_reason", tel_calls.last_disconnect_reason);
        }
        for (i = 0; i < tel_calls.n; i++) {
            snprintf(key, sizeof(key), "c.%u.id", (unsigned)i); bus_text_str(&b, key, tel_calls.e[i].id);
            snprintf(key, sizeof(key), "c.%u.num", (unsigned)i); bus_text_str(&b, key, tel_calls.e[i].num);
            snprintf(key, sizeof(key), "c.%u.name", (unsigned)i); bus_text_str(&b, key, tel_calls.e[i].name);
            snprintf(key, sizeof(key), "c.%u.st", (unsigned)i); bus_text_int(&b, key, tel_calls.e[i].status);
            snprintf(key, sizeof(key), "c.%u.dir", (unsigned)i); bus_text_int(&b, key, tel_calls.e[i].direction);
            if (tel_calls.e[i].label[0]) {
                snprintf(key, sizeof(key), "c.%u.lbl", (unsigned)i); bus_text_str(&b, key, tel_calls.e[i].label);
            }
            if (tel_calls.e[i].conferenced) {
                snprintf(key, sizeof(key), "c.%u.conf", (unsigned)i); bus_text_int(&b, key, 1);
            }
        }
        bus_send_text(EVT_TEL_CALLS, BUS_FLAG_STICKY, &b);
    }
    LOG_INFO(LOG_MODULE, "calls: active=%u st=%u dir=%u",
             (unsigned)tel_calls.n,
             tel_calls.n ? (unsigned)tel_calls.e[0].status : 0u,
             tel_calls.n ? (unsigned)tel_calls.e[0].direction : 0u);
    pthread_mutex_unlock(&tel_lock);
}

static void tel_on_cmd(uint16_t type, uint8_t flags, const uint8_t* p, uint32_t len, void* ctx) {
    uint8_t payload[16];
    size_t n;
    hook_result_t r;
    uint16_t msg;
    (void)type; (void)flags; (void)ctx;
    if (len < 2) return;
    switch (p[0]) {
        case TEL_CMD_MUTE:   msg = MSG_MUTE_STATUS_UPDATE; break;
        case TEL_CMD_HOLD:   msg = MSG_HOLD_STATUS_UPDATE; break;
        /* AcceptCall / EndCall carry Action as param 0 and no CallUUID: iOS then
         * takes the incoming call / the frontmost call (26.1
         * ACCCommunicationsFeaturePlugin acceptCallWithAction / endCallWithAction,
         * "No call UUID specified - falling back to ...").  Unlike CarPlay's HID
         * telephony keys this works in every call state, dialing included, and
         * does not depend on the car's HID descriptor. */
        case TEL_CMD_ACCEPT: msg = MSG_ACCEPT_CALL; break;
        case TEL_CMD_END:    msg = MSG_END_CALL; break;
        case TEL_CMD_SWAP:   msg = MSG_SWAP_CALLS; break;       /* iOS swapCalls */
        default: return;
    }
    /* Every other command is one u8 as param 0 (status or action; both use 0/1). */
    n = msg == MSG_SWAP_CALLS ? 0 : tel_build_status(payload, sizeof(payload), p[1] != 0);
    r = (n || msg == MSG_SWAP_CALLS) ? hook_inject_message(msg, payload, n) : HOOK_ERR_PARAM;
    if (r != HOOK_OK)
        LOG_WARN(LOG_MODULE, "cmd %u/%u not sent rc=%d", (unsigned)p[0], (unsigned)p[1], (int)r);
}

/* ---------------- module ---------------- */

static bool tel_on_message(hook_context_t* ctx, const iap2_frame_t* f) {
    if (ctx->direction == MSG_DIR_OUTGOING && f->msgid == MSG_START_CALL_STATE) {
        uint8_t payload[128];
        size_t n;
        bool send;
        pthread_mutex_lock(&tel_lock);
        send = !tel_lists_requested;
        tel_lists_requested = true;
        pthread_mutex_unlock(&tel_lock);
        if (!send) return false;
        n = tel_build_start_list_updates(payload, sizeof(payload), TEL_LIST_MAX, TEL_LIST_MAX);
        if (!n || hook_inject_message(MSG_START_LIST_UPDATES, payload, n) != HOOK_OK) {
            LOG_WARN(LOG_MODULE, "StartListUpdates not queued");
            pthread_mutex_lock(&tel_lock);
            tel_lists_requested = false;        /* next stock 0x4154 retries */
            pthread_mutex_unlock(&tel_lock);
        }
    } else if (ctx->direction == MSG_DIR_INCOMING && f->msgid == MSG_COMM_UPDATE) {
        tel_comm_t upd;
        if (tel_parse_comm_update(f->payload, f->payload_len, &upd)) publish_comm(&upd, NULL);
        else LOG_WARN(LOG_MODULE, "malformed CommunicationsUpdate len=%u", (unsigned)f->payload_len);
    } else if (ctx->direction == MSG_DIR_OUTGOING && f->msgid == MSG_START_POWER_UPDATES) {
        /* Stock subscribes to PowerUpdate for its own charging logic.  If it does not ask
         * for the battery, its request is repeated once with the battery params added: every
         * stock param stays in, so iOS keeps sending what stock asked for whether a second
         * StartPowerUpdates replaces or extends the first.  This runs in Encode, before stock's
         * message is on the wire, and the injection worker could overtake it; the extended
         * request therefore waits for the phone's first PowerUpdate, which proves stock's own
         * request has arrived. */
        uint8_t union_buf[sizeof(tel_power_union)];
        size_t n;
        if (!tel_battery_enabled) return false;
        n = tel_build_power_union(f->payload, f->payload_len, union_buf, sizeof(union_buf));
        pthread_mutex_lock(&tel_lock);
        if (tel_power_requested) {
            tel_power_union_len = 0;
        } else {
            if (n) memcpy(tel_power_union, union_buf, n);
            tel_power_union_len = n;
        }
        pthread_mutex_unlock(&tel_lock);
        {
            char hex[3 * 24 + 1];
            size_t i;
            for (i = 0; i < f->payload_len && i < 24; i++) snprintf(hex + 3 * i, 4, "%02X ", f->payload[i]);
            hex[3 * i] = 0;
            LOG_WARN(LOG_MODULE, "stock StartPowerUpdates [%s] -> %s", hex,
                     n ? "battery params added after the first PowerUpdate" : "already asks for the battery");
        }
    } else if (ctx->direction == MSG_DIR_INCOMING && f->msgid == MSG_POWER_UPDATE) {
        tel_power_t pwr;
        uint8_t payload[sizeof(tel_power_union)];
        size_t n;
        if (!tel_battery_enabled) return false;
        pthread_mutex_lock(&tel_lock);
        n = tel_power_union_len;
        if (n) memcpy(payload, tel_power_union, n);
        tel_power_union_len = 0;
        if (n) tel_power_requested = true;
        pthread_mutex_unlock(&tel_lock);
        if (n) {
            if (hook_inject_message(MSG_START_POWER_UPDATES, payload, n) == HOOK_OK) {
                LOG_WARN(LOG_MODULE, "StartPowerUpdates extended with battery level/state (%u bytes)", (unsigned)n);
            } else {
                LOG_WARN(LOG_MODULE, "StartPowerUpdates extension not queued");
                pthread_mutex_lock(&tel_lock);
                tel_power_requested = false;    /* the next stock 0xAE00 retries */
                pthread_mutex_unlock(&tel_lock);
            }
        }
        if (tel_parse_power_update(f->payload, f->payload_len, &pwr)) {
            bool log_hex, log_chg = false;
            int log_level, log_state;
            pthread_mutex_lock(&tel_lock);
            log_hex = tel_power_seen++ < 5;
            if ((pwr.has_level && pwr.level != tel_power_last_level) ||
                (pwr.has_state && pwr.state != tel_power_last_state)) {
                if (pwr.has_level) tel_power_last_level = pwr.level;
                if (pwr.has_state) tel_power_last_state = pwr.state;
                log_chg = true;
            }
            log_level = tel_power_last_level;
            log_state = tel_power_last_state;
            pthread_mutex_unlock(&tel_lock);
            if (log_hex) {
                char hex[3 * 24 + 1];
                size_t i;
                for (i = 0; i < f->payload_len && i < 24; i++) snprintf(hex + 3 * i, 4, "%02X ", f->payload[i]);
                hex[3 * i] = 0;
                LOG_WARN(LOG_MODULE, "PowerUpdate [%s]", hex);
            }
            if (log_chg) {
                LOG_WARN(LOG_MODULE, "iPhone battery %d%% charging=%d (PowerUpdate len=%u)",
                         log_level, log_state, (unsigned)f->payload_len);
            }
            (void)log_level;
            (void)log_state;
            if (pwr.has_level || pwr.has_state) publish_comm(NULL, &pwr);
        } else {
            LOG_WARN(LOG_MODULE, "malformed PowerUpdate len=%u", (unsigned)f->payload_len);
        }
    } else if (ctx->direction == MSG_DIR_INCOMING && f->msgid == MSG_CALL_STATE_UPDATE) {
        tel_call_t upd;
        if (tel_parse_call_state_update(f->payload, f->payload_len, &upd)) publish_calls(&upd);
        else LOG_WARN(LOG_MODULE, "malformed CallStateUpdate len=%u", (unsigned)f->payload_len);
    } else if (ctx->direction == MSG_DIR_INCOMING && f->msgid == MSG_LIST_UPDATE) {
        static tel_lists_t upd;                 /* Cinemo's receive thread only */
        if (tel_parse_list_update(f->payload, f->payload_len, &upd)) publish_lists(&upd);
        else LOG_WARN(LOG_MODULE, "malformed ListUpdate len=%u", (unsigned)f->payload_len);
    }
    return false;                               /* stock keeps every message */
}

static void tel_on_state(hook_context_t* ctx, int event, void* data) {
    (void)ctx; (void)data;
    if (event == HOOK_EVENT_IDENTIFY_START || event == HOOK_EVENT_DISCONNECT) {
        pthread_mutex_lock(&tel_lock);
        tel_lists_requested = false;
        tel_power_requested = false;
        tel_power_union_len = 0;
        tel_power_last_level = -1;
        tel_power_last_state = -1;
        tel_power_seen = 0;
        pthread_mutex_unlock(&tel_lock);
        publish_lists(NULL);
        publish_comm(NULL, NULL);
        publish_calls(NULL);
    }
}

static void tel_init(void) {
    pthread_mutex_lock(&tel_lock);
    tel_lists_requested = false;
    tel_power_requested = false;
    tel_power_union_len = 0;
    tel_power_last_level = -1;
    tel_power_last_state = -1;
    tel_power_seen = 0;
    pthread_mutex_unlock(&tel_lock);
    bus_set_sticky(EVT_TEL_LISTS, true);
    bus_set_sticky(EVT_TEL_COMM, true);
    bus_set_sticky(EVT_TEL_CALLS, true);
    bus_on(CMD_TEL, tel_on_cmd, NULL);
    bus_add_periodic_tick(tel_periodic_tick);
    tel_battery_enabled = tel_env_on("IAP2_PHONE_BATTERY", true);
    publish_lists(NULL);                        /* known baseline for Java */
    publish_comm(NULL, NULL);
    publish_calls(NULL);
}

static void tel_shutdown(void) {
    bus_remove_periodic_tick(tel_periodic_tick);
    bus_off(CMD_TEL);
}

const hook_module_def_t tel_module_def = {
    .name = "telephony",
    .priority = HOOK_PRIORITY_LOW,
    .msg_filter = tel_msg_filter,
    .msg_filter_count = sizeof(tel_msg_filter) / sizeof(tel_msg_filter[0]),
    .on_message = tel_on_message,
    .on_state = tel_on_state,
    .on_init = tel_init,
    .on_shutdown = tel_shutdown,
};
