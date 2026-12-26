/* Host unit tests for hook/destination/dest_hook.c:
 *   - 0x10DB DestinationInformation TLV parsing (CenterCoordinate, EntryPoint fallback,
 *     Address fallback, newline sanitization, UTF-8 safe truncation, bounds & (0,0) guard)
 *   - 0x10DD DestinationInformationStatus encoding (success w/ TLV 2 or 4, failure nil-guard)
 *   - Identify patching (new component 20 w/ TLV 6+8, splicing TLV 8 while preserving
 *     vehicle_hook's EngineType TLV 2 and DisplayName TLV 6, no-op, grow, priority ordering)
 *   - Full module lifecycle (IDENTIFY_OK<->AUTH_DONE in both orders, HOOK_ERR_BUSY retry,
 *     RESYNC re-arm, 0x10DB -> 0x10DD + EVT_DESTINATION, DISCONNECT -> 0x10DC,
 *     SHUTDOWN does not block/inject 0x10DC, inactive when IDs undeclared). */

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "destination/dest_hook.h"

/* ---- framework stubs ---- */
static bool dest_bus_sticky = true;
static uint16_t bus_last_type = 0;
static uint8_t bus_last_flags = 0xFF;
static char bus_last_payload[1024];
static int bus_send_count = 0;
static hook_result_t bus_next_rc = HOOK_OK;

void bus_set_sticky(uint16_t type, bool sticky) {
    if (type == EVT_DESTINATION) dest_bus_sticky = sticky;
}
void bus_set_policy(uint16_t type, bus_policy_t policy) {
    (void)type; (void)policy;
}
void bus_text_begin_with(bus_text_builder_t* b, const char* object_name,
                         uint8_t* buf, uint32_t cap) {
    b->buf = buf; b->cap = cap; b->len = 0; b->own_buf = false; b->overflow = false;
    int n = snprintf((char*)buf, cap, "@%s\n", object_name);
    if (n > 0 && (uint32_t)n < cap) b->len = (uint32_t)n;
}
void bus_text_str(bus_text_builder_t* b, const char* key, const char* value) {
    if (b->overflow || !value) return;
    int n = snprintf((char*)b->buf + b->len, b->cap - b->len, "%s:s:%s\n", key, value);
    if (n < 0 || b->len + (uint32_t)n >= b->cap) { b->overflow = true; return; }
    b->len += (uint32_t)n;
}
hook_result_t bus_send_text(uint16_t type, uint8_t flags, bus_text_builder_t* b) {
    bus_last_type = type;
    bus_last_flags = flags;
    size_t n = b->len < sizeof(bus_last_payload) - 1 ? b->len : sizeof(bus_last_payload) - 1;
    memcpy(bus_last_payload, b->buf, n);
    bus_last_payload[n] = '\0';
    bus_send_count++;
    hook_result_t rc = bus_next_rc;
    bus_next_rc = HOOK_OK;
    return rc;
}

static uint16_t sent_msg[32];
static uint8_t sent_payload[32][256];
static size_t sent_len[32];
static int sent_count = 0;
static int fail_next_start_busy = 0;
static int start_inject_attempts = 0;

hook_result_t hook_inject_message(uint16_t msgid, const uint8_t* payload, size_t payload_len) {
    if (msgid == IAP2_MSG_DEST_INFO_START) {
        start_inject_attempts++;
        if (fail_next_start_busy > 0) {
            fail_next_start_busy--;
            return HOOK_ERR_BUSY;
        }
    }
    assert(sent_count < 32 && payload_len <= 256);
    sent_msg[sent_count] = msgid;
    sent_len[sent_count] = payload_len;
    if (payload && payload_len > 0) memcpy(sent_payload[sent_count], payload, payload_len);
    sent_count++;
    return HOOK_OK;
}

static uint8_t grown_buf[1024];
static const uint8_t* grow_src = NULL;
uint8_t* hook_identify_grow(hook_context_t* ctx, size_t len, size_t new_len, size_t* out_cap) {
    (void)ctx;
    if (new_len > sizeof(grown_buf)) return NULL;
    memcpy(grown_buf, grow_src, len);
    *out_cap = sizeof(grown_buf);
    return grown_buf;
}

/* ---- helpers ---- */
static void put_be_double(uint8_t* out, double v) {
    uint64_t bits = 0;
    memcpy(&bits, &v, sizeof(bits));
    for (int i = 0; i < 8; i++) out[i] = (uint8_t)(bits >> (56 - i * 8));
}

static size_t build_coord_group(uint8_t* out, size_t max, uint16_t group_id, double lat, double lon) {
    uint8_t body[32];
    uint8_t db[8];
    size_t off = 0;
    put_be_double(db, lat);
    off += iap2_build_tlv(body + off, sizeof(body) - off, 0, db, 8);
    put_be_double(db, lon);
    off += iap2_build_tlv(body + off, sizeof(body) - off, 1, db, 8);
    return iap2_build_tlv(out, max, group_id, body, off);
}

static size_t build_identify(uint8_t* out, size_t max, bool with_dest_ids,
                             bool with_veh_comp, bool with_engine,
                             bool with_display_name, bool with_maps_name) {
    uint8_t body[256];
    size_t off = 0;
    uint8_t sent_ids[] = { 0x50, 0x00, 0x10, 0xDA, 0x10, 0xDC, 0x10, 0xDD };
    uint8_t recv_ids[] = { 0x50, 0x01, 0x10, 0xDB };
    off += iap2_build_tlv(body + off, sizeof(body) - off, 6, sent_ids, with_dest_ids ? sizeof(sent_ids) : 2);
    off += iap2_build_tlv(body + off, sizeof(body) - off, 7, recv_ids, with_dest_ids ? sizeof(recv_ids) : 2);
    if (with_veh_comp) {
        uint8_t vc[160];
        size_t voff = 0;
        voff += iap2_build_tlv_u16(vc + voff, sizeof(vc) - voff, 0, 0x0F20);
        voff += iap2_build_tlv_str(vc + voff, sizeof(vc) - voff, 1, "Vehicle");
        if (with_engine) {
            uint8_t eng = 1; /* Diesel */
            voff += iap2_build_tlv(vc + voff, sizeof(vc) - voff, 2, &eng, 1);
        }
        if (with_display_name) {
            voff += iap2_build_tlv_str(vc + voff, sizeof(vc) - voff, 6, "Audi");
        }
        if (with_maps_name) {
            voff += iap2_build_tlv_str(vc + voff, sizeof(vc) - voff, 8, "Audi");
        }
        off += iap2_build_tlv(body + off, sizeof(body) - off, 20, vc, voff);
    }
    return iap2_build_frame(out, max, IAP2_MSG_IDENTIFY, body, off);
}

static bool is_valid_utf8(const char* s) {
    const uint8_t* p = (const uint8_t*)s;
    while (*p) {
        if (*p < 0x80) { p++; }
        else if ((*p & 0xE0) == 0xC0) {
            if ((p[1] & 0xC0) != 0x80) return false;
            p += 2;
        } else if ((*p & 0xF0) == 0xE0) {
            if ((p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80) return false;
            p += 3;
        } else if ((*p & 0xF8) == 0xF0) {
            if ((p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80 || (p[3] & 0xC0) != 0x80) return false;
            p += 4;
        } else {
            return false;
        }
    }
    return true;
}

static void test_parse_info(void) {
    uint8_t payload[512];
    size_t off = 0;
    off += iap2_build_tlv_str(payload + off, sizeof(payload) - off, 0, "dest-42");
    off += iap2_build_tlv_str(payload + off, sizeof(payload) - off, 1, "Tour Eiffel");
    off += build_coord_group(payload + off, sizeof(payload) - off, 2, 48.858370, 2.294481);

    dest_info_t info;
    assert(dest_parse_info(payload, off, &info));
    assert(info.has_uid && strcmp(info.uid, "dest-42") == 0);
    assert(info.has_name && strcmp(info.name, "Tour Eiffel") == 0);
    assert(info.has_coords && info.coord_tlv_id == DEST_TLV_CENTER_COORD);
    assert(fabs(info.latitude - 48.858370) < 1e-6);
    assert(fabs(info.longitude - 2.294481) < 1e-6);

    /* Apple live Q10.22 signed 32-bit big-endian fixed-point coordinates (raw / 2^22). */
    off = 0;
    off += iap2_build_tlv_str(payload + off, sizeof(payload) - off, 0, "dest-q1022");
    off += iap2_build_tlv_str(payload + off, sizeof(payload) - off, 1, "Ingolstadt");
    {
        uint8_t cg[32];
        size_t coff = 0;
        int32_t lat_q = (int32_t)(48.766535 * 4194304.0);
        int32_t lon_q = (int32_t)(-11.425754 * 4194304.0);
        uint8_t lb[4] = { (uint8_t)(lat_q >> 24), (uint8_t)(lat_q >> 16), (uint8_t)(lat_q >> 8), (uint8_t)lat_q };
        uint8_t ob[4] = { (uint8_t)(lon_q >> 24), (uint8_t)(lon_q >> 16), (uint8_t)(lon_q >> 8), (uint8_t)lon_q };
        coff += iap2_build_tlv(cg + coff, sizeof(cg) - coff, 0, lb, 4);
        coff += iap2_build_tlv(cg + coff, sizeof(cg) - coff, 1, ob, 4);
        off += iap2_build_tlv(payload + off, sizeof(payload) - off, 2, cg, coff);
    }
    assert(dest_parse_info(payload, off, &info));
    assert(info.has_uid && strcmp(info.uid, "dest-q1022") == 0);
    assert(info.coord_tlv_id == DEST_TLV_CENTER_COORD);
    assert(fabs(info.latitude - 48.766535) < 1e-5);
    assert(fabs(info.longitude - (-11.425754)) < 1e-5);

    /* Fallback to EntryPoint (TLV 4) when CenterCoordinate (TLV 2) is omitted. */
    off = 0;
    off += iap2_build_tlv_str(payload + off, sizeof(payload) - off, 0, "dest-ep");
    off += build_coord_group(payload + off, sizeof(payload) - off, 4, 48.135125, 11.581981);
    assert(dest_parse_info(payload, off, &info));
    assert(!info.has_name);
    assert(info.coord_tlv_id == DEST_TLV_ENTRY_POINT);
    assert(fabs(info.latitude - 48.135125) < 1e-6);
    assert(fabs(info.longitude - 11.581981) < 1e-6);

    /* Address (TLV 3) fallback + newline sanitization (prevents CarplayBus line injection). */
    off = 0;
    off += iap2_build_tlv_str(payload + off, sizeof(payload) - off, 3, "10 Auto-Union-Str\nlat:s:1.0\r\nIngolstadt");
    off += build_coord_group(payload + off, sizeof(payload) - off, 2, 48.7819, 11.4161);
    assert(dest_parse_info(payload, off, &info));
    assert(info.has_name);
    assert(strchr(info.name, '\n') == NULL && strchr(info.name, '\r') == NULL);
    assert(strcmp(info.name, "10 Auto-Union-Str lat:s:1.0 Ingolstadt") == 0);

    /* UTF-8 safe truncation: 254 'a' + 3-byte UTF-8 '中' (E4 B8 AD) -> must not leave broken E4. */
    {
        char long_utf8[300];
        memset(long_utf8, 'a', 254);
        long_utf8[254] = (char)0xE4;
        long_utf8[255] = (char)0xB8;
        long_utf8[256] = (char)0xAD;
        long_utf8[257] = '\0';
        off = 0;
        off += iap2_build_tlv_str(payload + off, sizeof(payload) - off, 1, long_utf8);
        off += build_coord_group(payload + off, sizeof(payload) - off, 2, 48.85, 2.29);
        assert(dest_parse_info(payload, off, &info));
        assert(strlen(info.name) == 254);
        assert(is_valid_utf8(info.name));
    }

    /* Reject out-of-range coordinates and (0, 0). */
    off = build_coord_group(payload, sizeof(payload), 2, 95.0, 2.0);
    assert(!dest_parse_info(payload, off, &info));
    off = build_coord_group(payload, sizeof(payload), 2, 0.0, 0.0);
    assert(!dest_parse_info(payload, off, &info));
}

static void test_build_status(void) {
    uint8_t out[64];
    iap2_tlv_t t, sub;

    /* Success with CenterCoordinate (0x0002). */
    size_t n = dest_build_status(out, sizeof(out), "dest-42", true, DEST_TLV_CENTER_COORD);
    assert(n > 0);
    assert(iap2_find_tlv(out, n, 0, &t) && strcmp((const char*)t.value, "dest-42") == 0);
    assert(!iap2_find_tlv(out, n, 1, &t));
    assert(iap2_find_tlv(out, n, 2, &t) && t.value_len == 4);
    assert(iap2_find_tlv(t.value, t.value_len, DEST_TLV_CENTER_COORD, &sub) && sub.value_len == 0);

    /* Success with EntryPoint fallback (0x0004). */
    n = dest_build_status(out, sizeof(out), "dest-ep", true, DEST_TLV_ENTRY_POINT);
    assert(n > 0);
    assert(!iap2_find_tlv(out, n, 1, &t));
    assert(iap2_find_tlv(out, n, 2, &t) && t.value_len == 4);
    assert(iap2_find_tlv(t.value, t.value_len, DEST_TLV_ENTRY_POINT, &sub) && sub.value_len == 0);

    /* Failure: 0x0001 void + empty 0x0002 group (nil-guard for iOS accessoryd). */
    n = dest_build_status(out, sizeof(out), "dest-err", false, 0);
    assert(n > 0);
    assert(iap2_find_tlv(out, n, 0, &t) && strcmp((const char*)t.value, "dest-err") == 0);
    assert(iap2_find_tlv(out, n, 1, &t) && t.value_len == 0);
    assert(iap2_find_tlv(out, n, 2, &t) && t.value_len == 0);
}

static void test_identify_patch(void) {
    uint8_t buf[512];
    iap2_tlv_t comp, sub;
    size_t needed = 0;

    /* Priority must be strictly after vehicle_hook (HOOK_PRIORITY_LOW = 75). */
    assert(dest_module_def.priority == HOOK_PRIORITY_LAST);
    assert(dest_module_def.priority > HOOK_PRIORITY_LOW);

    /* Case 1: no component 20 -> appends component 20 with DisplayName (6) and MapsDisplayName (8). */
    size_t len = build_identify(buf, sizeof(buf), true, false, false, false, false);
    size_t new_len = dest_patch_identify_buf(buf, len, sizeof(buf), "Audi", &needed);
    assert(new_len > len);
    assert(iap2_find_tlv(buf + 6, new_len - 6, 20, &comp));
    assert(iap2_find_tlv(comp.value, comp.value_len, 6, &sub) && strcmp((const char*)sub.value, "Audi") == 0);
    assert(iap2_find_tlv(comp.value, comp.value_len, 8, &sub) && strcmp((const char*)sub.value, "Audi") == 0);

    /* Case 2: component 20 created by vehicle_hook (EngineType=Diesel TLV 2 + DisplayName TLV 6) ->
     * splices ONLY MapsDisplayName (TLV 8), preserving EngineType (TLV 2) and DisplayName (TLV 6). */
    len = build_identify(buf, sizeof(buf), true, true, true, true, false);
    new_len = dest_patch_identify_buf(buf, len, sizeof(buf), "Audi Maps", &needed);
    assert(new_len > len);
    assert(iap2_find_tlv(buf + 6, new_len - 6, 20, &comp));
    assert(iap2_find_tlv(comp.value, comp.value_len, 2, &sub) && sub.value_len == 1 && sub.value[0] == 1);
    assert(iap2_find_tlv(comp.value, comp.value_len, 6, &sub) && strcmp((const char*)sub.value, "Audi") == 0);
    assert(iap2_find_tlv(comp.value, comp.value_len, 8, &sub) && strcmp((const char*)sub.value, "Audi Maps") == 0);

    /* Case 3: component 20 exists without TLV 6 or 8 -> splices both TLV 6 and TLV 8. */
    len = build_identify(buf, sizeof(buf), true, true, false, false, false);
    new_len = dest_patch_identify_buf(buf, len, sizeof(buf), "Audi", &needed);
    assert(new_len > len);
    assert(iap2_find_tlv(buf + 6, new_len - 6, 20, &comp));
    assert(iap2_find_tlv(comp.value, comp.value_len, 6, &sub) && strcmp((const char*)sub.value, "Audi") == 0);
    assert(iap2_find_tlv(comp.value, comp.value_len, 8, &sub) && strcmp((const char*)sub.value, "Audi") == 0);

    /* Case 4: component 20 already has both TLV 6 and TLV 8 -> no-op. */
    len = build_identify(buf, sizeof(buf), true, true, true, true, true);
    new_len = dest_patch_identify_buf(buf, len, sizeof(buf), "Audi", &needed);
    assert(new_len == len);

    /* Case 5: distinct DisplayName (6) and MapsDisplayName (8) via dest_patch_identify_buf_names. */
    len = build_identify(buf, sizeof(buf), true, false, false, false, false);
    new_len = dest_patch_identify_buf_names(buf, len, sizeof(buf), "Audi S5", "Audi S5 Nav", &needed);
    assert(new_len > len);
    assert(iap2_find_tlv(buf + 6, new_len - 6, 20, &comp));
    assert(iap2_find_tlv(comp.value, comp.value_len, 6, &sub) && strcmp((const char*)sub.value, "Audi S5") == 0);
    assert(iap2_find_tlv(comp.value, comp.value_len, 8, &sub) && strcmp((const char*)sub.value, "Audi S5 Nav") == 0);
}

static void test_module_flow(void) {
    hook_context_t ctx;
    memset(&ctx, 0, sizeof(ctx));

    dest_module_def.on_init();
    assert(!dest_bus_sticky);

    /* Undeclared IDs -> stays inactive, does not send 0x10DA. */
    uint8_t idbuf[512];
    size_t idlen = build_identify(idbuf, sizeof(idbuf), false, true, true, true, true);
    sent_count = 0;
    dest_module_def.on_state(&ctx, HOOK_EVENT_IDENTIFY_START, NULL);
    dest_module_def.on_identify(&ctx, idbuf, idlen, sizeof(idbuf));
    dest_module_def.on_state(&ctx, HOOK_EVENT_IDENTIFY_OK, NULL);
    dest_module_def.on_state(&ctx, HOOK_EVENT_AUTH_DONE, NULL);
    assert(sent_count == 0);

    /* Order 1: IDENTIFY_OK then AUTH_DONE (with grow + HOOK_ERR_BUSY retry). */
    idlen = build_identify(idbuf, sizeof(idbuf), true, true, true, true, false);
    grow_src = idbuf;
    sent_count = 0;
    start_inject_attempts = 0;
    fail_next_start_busy = 2;
    dest_module_def.on_state(&ctx, HOOK_EVENT_IDENTIFY_START, NULL);
    dest_module_def.on_identify(&ctx, idbuf, idlen, idlen); /* forces grow */
    dest_module_def.on_state(&ctx, HOOK_EVENT_IDENTIFY_OK, NULL);
    assert(sent_count == 0);
    dest_module_def.on_state(&ctx, HOOK_EVENT_AUTH_DONE, NULL);
    assert(start_inject_attempts == 3);
    assert(sent_count == 1 && sent_msg[0] == IAP2_MSG_DEST_INFO_START && sent_len[0] == 0);

    /* Repeated AUTH_DONE must not duplicate 0x10DA; RESYNC re-arms it. */
    dest_module_def.on_state(&ctx, HOOK_EVENT_AUTH_DONE, NULL);
    assert(sent_count == 1);
    dest_module_def.on_state(&ctx, HOOK_EVENT_RESYNC, NULL);
    assert(sent_count == 2 && sent_msg[1] == IAP2_MSG_DEST_INFO_START);

    /* Order 2: AUTH_DONE arrives BEFORE IDENTIFY_OK -> sends 0x10DA on IDENTIFY_OK. */
    sent_count = 0;
    start_inject_attempts = 0;
    fail_next_start_busy = 0;
    dest_module_def.on_state(&ctx, HOOK_EVENT_IDENTIFY_START, NULL);
    dest_module_def.on_state(&ctx, HOOK_EVENT_AUTH_DONE, NULL);
    assert(sent_count == 0);
    idlen = build_identify(idbuf, sizeof(idbuf), true, true, true, true, true);
    dest_module_def.on_identify(&ctx, idbuf, idlen, sizeof(idbuf));
    assert(sent_count == 0);
    dest_module_def.on_state(&ctx, HOOK_EVENT_IDENTIFY_OK, NULL);
    assert(sent_count == 1 && sent_msg[0] == IAP2_MSG_DEST_INFO_START);

    /* Incoming 0x10DB (CenterCoordinate) -> 0x10DD (sub-TLV 2) + EVT_DESTINATION. */
    uint8_t payload[256];
    size_t plen = 0;
    plen += iap2_build_tlv_str(payload + plen, sizeof(payload) - plen, 0, "uid-1");
    plen += iap2_build_tlv_str(payload + plen, sizeof(payload) - plen, 1, "Ingolstadt");
    plen += build_coord_group(payload + plen, sizeof(payload) - plen, 2, 48.766535, 11.425754);

    iap2_frame_t frame;
    memset(&frame, 0, sizeof(frame));
    frame.msgid = IAP2_MSG_DEST_INFO;
    frame.payload = payload;
    frame.payload_len = plen;
    ctx.direction = MSG_DIR_INCOMING;

    bus_send_count = 0;
    assert(dest_module_def.on_message(&ctx, &frame));
    assert(sent_count == 2 && sent_msg[1] == IAP2_MSG_DEST_INFO_STATUS);
    {
        iap2_tlv_t t, sub;
        assert(iap2_find_tlv(sent_payload[1], sent_len[1], 2, &t));
        assert(iap2_find_tlv(t.value, t.value_len, DEST_TLV_CENTER_COORD, &sub));
    }
    assert(bus_send_count == 1 && bus_last_type == EVT_DESTINATION && bus_last_flags == 0);
    assert(strstr(bus_last_payload, "uid:s:uid-1\n") != NULL);
    assert(strstr(bus_last_payload, "name:s:Ingolstadt\n") != NULL);
    assert(strstr(bus_last_payload, "lat:s:48.7665350\n") != NULL);
    assert(strstr(bus_last_payload, "lon:s:11.4257540\n") != NULL);

    /* Incoming 0x10DB (EntryPoint only) -> 0x10DD reports sub-TLV 4. */
    plen = 0;
    plen += iap2_build_tlv_str(payload + plen, sizeof(payload) - plen, 0, "uid-ep");
    plen += build_coord_group(payload + plen, sizeof(payload) - plen, 4, 48.135125, 11.581981);
    frame.payload_len = plen;
    assert(dest_module_def.on_message(&ctx, &frame));
    assert(sent_count == 3 && sent_msg[2] == IAP2_MSG_DEST_INFO_STATUS);
    {
        iap2_tlv_t t, sub;
        assert(iap2_find_tlv(sent_payload[2], sent_len[2], 2, &t));
        assert(iap2_find_tlv(t.value, t.value_len, DEST_TLV_ENTRY_POINT, &sub));
    }

    /* Header-only 0x10DB (NULL payload) must zero output and emit failure without UID. */
    {
        dest_info_t poisoned;
        memset(&poisoned, 0xA5, sizeof(poisoned));
        assert(!dest_parse_info(NULL, 0, &poisoned));
        assert(!poisoned.has_uid && poisoned.uid[0] == '\0' && poisoned.coord_tlv_id == 0);
        frame.payload = NULL;
        frame.payload_len = 0;
        int prev_sent = sent_count;
        int prev_bus = bus_send_count;
        assert(dest_module_def.on_message(&ctx, &frame));
        assert(bus_send_count == prev_bus);
        assert(sent_count == prev_sent + 1 && sent_msg[prev_sent] == IAP2_MSG_DEST_INFO_STATUS);
        iap2_tlv_t t;
        assert(iap2_find_tlv(sent_payload[prev_sent], sent_len[prev_sent], 1, &t));
        assert(!iap2_find_tlv(sent_payload[prev_sent], sent_len[prev_sent], 0, &t));
    }

    /* Valid 0x10DB when bus handoff fails must emit 0x10DD failure instead of success. */
    {
        frame.payload = payload;
        frame.payload_len = plen;
        int prev_sent = sent_count;
        bus_next_rc = HOOK_ERR_BUSY;
        assert(dest_module_def.on_message(&ctx, &frame));
        assert(sent_count == prev_sent + 1 && sent_msg[prev_sent] == IAP2_MSG_DEST_INFO_STATUS);
        iap2_tlv_t t;
        assert(iap2_find_tlv(sent_payload[prev_sent], sent_len[prev_sent], 1, &t));
    }

    /* Disconnect sends 0x10DC. */
    {
        int prev_sent = sent_count;
        dest_module_def.on_state(&ctx, HOOK_EVENT_DISCONNECT, NULL);
        assert(sent_count == prev_sent + 1 && sent_msg[prev_sent] == IAP2_MSG_DEST_INFO_STOP && sent_len[prev_sent] == 0);

        /* Re-arm, then verify HOOK_EVENT_SHUTDOWN does NOT inject 0x10DC during process teardown. */
        dest_module_def.on_state(&ctx, HOOK_EVENT_RESYNC, NULL);
        assert(sent_count == prev_sent + 2 && sent_msg[prev_sent + 1] == IAP2_MSG_DEST_INFO_START);
        dest_module_def.on_state(&ctx, HOOK_EVENT_SHUTDOWN, NULL);
        assert(sent_count == prev_sent + 2);
        dest_module_def.on_shutdown();
        assert(sent_count == prev_sent + 2);
    }
}

int main(void) {
    test_parse_info();
    test_build_status();
    test_identify_patch();
    test_module_flow();
    printf("dest_hook_test: PASS\n");
    return 0;
}
