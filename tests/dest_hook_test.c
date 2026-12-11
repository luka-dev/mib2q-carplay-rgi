/* Host unit tests for hook/destination/dest_hook.c:
 *   - 0x10DB DestinationInformation TLV parsing (CenterCoordinate, EntryPoint fallback, bounds)
 *   - 0x10DD DestinationInformationStatus encoding (success / failure)
 *   - Identify patching (new component 20, splicing MapsDisplayName, no-op, grow)
 *   - Full module lifecycle (0x10DA start, 0x10DB -> 0x10DD + EVT_DESTINATION, 0x10DC stop,
 *     and inactive behavior when dio_manager.json did not declare the 4 IDs). */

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
    return HOOK_OK;
}

static uint16_t sent_msg[16];
static uint8_t sent_payload[16][256];
static size_t sent_len[16];
static int sent_count = 0;

hook_result_t hook_inject_message(uint16_t msgid, const uint8_t* payload, size_t payload_len) {
    assert(sent_count < 16 && payload_len <= 256);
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

static size_t build_identify(uint8_t* out, size_t max, bool with_dest_ids, bool with_veh_comp, bool with_maps_name) {
    uint8_t body[256];
    size_t off = 0;
    uint8_t sent_ids[] = { 0x50, 0x00, 0x10, 0xDA, 0x10, 0xDC, 0x10, 0xDD };
    uint8_t recv_ids[] = { 0x50, 0x01, 0x10, 0xDB };
    off += iap2_build_tlv(body + off, sizeof(body) - off, 6, sent_ids, with_dest_ids ? sizeof(sent_ids) : 2);
    off += iap2_build_tlv(body + off, sizeof(body) - off, 7, recv_ids, with_dest_ids ? sizeof(recv_ids) : 2);
    if (with_veh_comp) {
        uint8_t vc[128];
        size_t voff = 0;
        voff += iap2_build_tlv_u16(vc + voff, sizeof(vc) - voff, 0, 0x0001);
        voff += iap2_build_tlv_str(vc + voff, sizeof(vc) - voff, 1, "StockVeh");
        if (with_maps_name) {
            voff += iap2_build_tlv_str(vc + voff, sizeof(vc) - voff, 6, "Audi");
        }
        off += iap2_build_tlv(body + off, sizeof(body) - off, 20, vc, voff);
    }
    return iap2_build_frame(out, max, IAP2_MSG_IDENTIFY, body, off);
}

static void test_parse_info(void) {
    uint8_t payload[256];
    size_t off = 0;
    off += iap2_build_tlv_str(payload + off, sizeof(payload) - off, 0, "dest-42");
    off += iap2_build_tlv_str(payload + off, sizeof(payload) - off, 1, "Tour Eiffel");
    off += build_coord_group(payload + off, sizeof(payload) - off, 2, 48.858370, 2.294481);

    dest_info_t info;
    assert(dest_parse_info(payload, off, &info));
    assert(info.has_uid && strcmp(info.uid, "dest-42") == 0);
    assert(info.has_name && strcmp(info.name, "Tour Eiffel") == 0);
    assert(info.has_coords);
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
    assert(fabs(info.latitude - 48.766535) < 1e-5);
    assert(fabs(info.longitude - (-11.425754)) < 1e-5);

    /* Fallback to EntryPoint (TLV 4) when CenterCoordinate (TLV 2) is omitted. */
    off = 0;
    off += iap2_build_tlv_str(payload + off, sizeof(payload) - off, 0, "dest-ep");
    off += build_coord_group(payload + off, sizeof(payload) - off, 4, 48.135125, 11.581981);
    assert(dest_parse_info(payload, off, &info));
    assert(fabs(info.latitude - 48.135125) < 1e-6);
    assert(fabs(info.longitude - 11.581981) < 1e-6);

    /* Reject out-of-range coordinates and (0, 0). */
    off = build_coord_group(payload, sizeof(payload), 2, 95.0, 2.0);
    assert(!dest_parse_info(payload, off, &info));
    off = build_coord_group(payload, sizeof(payload), 2, 0.0, 0.0);
    assert(!dest_parse_info(payload, off, &info));
}

static void test_build_status(void) {
    uint8_t out[64];
    iap2_tlv_t t;

    size_t n = dest_build_status(out, sizeof(out), "dest-42", true);
    assert(n > 0);
    assert(iap2_find_tlv(out, n, 0, &t) && strcmp((const char*)t.value, "dest-42") == 0);
    assert(!iap2_find_tlv(out, n, 1, &t));
    assert(iap2_find_tlv(out, n, 2, &t) && t.value_len == 4);
    {
        iap2_tlv_t sub;
        assert(iap2_find_tlv(t.value, t.value_len, 2, &sub) && sub.value_len == 0);
    }

    n = dest_build_status(out, sizeof(out), "dest-err", false);
    assert(n > 0);
    assert(iap2_find_tlv(out, n, 0, &t) && strcmp((const char*)t.value, "dest-err") == 0);
    assert(iap2_find_tlv(out, n, 1, &t) && t.value_len == 0);
    assert(iap2_find_tlv(out, n, 2, &t) && t.value_len == 0);
}

static void test_identify_patch(void) {
    uint8_t buf[512];
    iap2_tlv_t comp, sub;
    size_t needed = 0;

    /* Case 1: no component 20 -> appends component 20 with MapsDisplayName="Audi". */
    size_t len = build_identify(buf, sizeof(buf), true, false, false);
    size_t new_len = dest_patch_identify_buf(buf, len, sizeof(buf), "Audi", &needed);
    assert(new_len > len);
    assert(iap2_find_tlv(buf + 6, new_len - 6, 20, &comp));
    assert(iap2_find_tlv(comp.value, comp.value_len, 6, &sub));
    assert(strcmp((const char*)sub.value, "Audi") == 0);

    /* Case 2: component 20 exists without TLV 6 -> splices TLV 6 inside component 20. */
    len = build_identify(buf, sizeof(buf), true, true, false);
    new_len = dest_patch_identify_buf(buf, len, sizeof(buf), "Audi", &needed);
    assert(new_len > len);
    assert(iap2_find_tlv(buf + 6, new_len - 6, 20, &comp));
    assert(iap2_find_tlv(comp.value, comp.value_len, 1, &sub) && strcmp((const char*)sub.value, "StockVeh") == 0);
    assert(iap2_find_tlv(comp.value, comp.value_len, 6, &sub) && strcmp((const char*)sub.value, "Audi") == 0);

    /* Case 3: component 20 already has TLV 6 -> no-op. */
    len = build_identify(buf, sizeof(buf), true, true, true);
    new_len = dest_patch_identify_buf(buf, len, sizeof(buf), "Audi", &needed);
    assert(new_len == len);
}

static void test_module_flow(void) {
    hook_context_t ctx;
    memset(&ctx, 0, sizeof(ctx));

    dest_module_def.on_init();
    assert(!dest_bus_sticky);

    /* Undeclared IDs -> stays inactive, does not send 0x10DA. */
    uint8_t idbuf[512];
    size_t idlen = build_identify(idbuf, sizeof(idbuf), false, true, true);
    sent_count = 0;
    dest_module_def.on_identify(&ctx, idbuf, idlen, sizeof(idbuf));
    dest_module_def.on_state(&ctx, HOOK_EVENT_IDENTIFY_OK, NULL);
    assert(sent_count == 0);

    /* Declared IDs -> Identify OK does not send yet; Auth Done schedules 0x10DA
     * (+2s in production, immediate under DEST_HOOK_TESTING); 0x10DB triggers 0x10DD + EVT_DESTINATION. */
    idlen = build_identify(idbuf, sizeof(idbuf), true, true, false);
    grow_src = idbuf;
    dest_module_def.on_identify(&ctx, idbuf, idlen, idlen); /* forces grow */
    dest_module_def.on_state(&ctx, HOOK_EVENT_IDENTIFY_OK, NULL);
    assert(sent_count == 0);
    dest_module_def.on_state(&ctx, HOOK_EVENT_AUTH_DONE, NULL);
    assert(sent_count == 1 && sent_msg[0] == IAP2_MSG_DEST_INFO_START && sent_len[0] == 0);
    /* Repeated auth_done must not duplicate 0x10DA; resync (BT->Wi-Fi handoff) re-arms it. */
    dest_module_def.on_state(&ctx, HOOK_EVENT_AUTH_DONE, NULL);
    assert(sent_count == 1);
    dest_module_def.on_state(&ctx, HOOK_EVENT_RESYNC, NULL);
    assert(sent_count == 2 && sent_msg[1] == IAP2_MSG_DEST_INFO_START);
    sent_count = 1;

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
    assert(bus_send_count == 1 && bus_last_type == EVT_DESTINATION && bus_last_flags == 0);
    assert(strstr(bus_last_payload, "uid:s:uid-1\n") != NULL);
    assert(strstr(bus_last_payload, "name:s:Ingolstadt\n") != NULL);
    assert(strstr(bus_last_payload, "lat:s:48.7665350\n") != NULL);
    assert(strstr(bus_last_payload, "lon:s:11.4257540\n") != NULL);

    /* Disconnect sends 0x10DC. */
    dest_module_def.on_state(&ctx, HOOK_EVENT_DISCONNECT, NULL);
    assert(sent_count == 3 && sent_msg[2] == IAP2_MSG_DEST_INFO_STOP && sent_len[2] == 0);

    dest_module_def.on_shutdown();
}

int main(void) {
    test_parse_info();
    test_build_status();
    test_identify_patch();
    test_module_flow();
    printf("dest_hook_test: PASS\n");
    return 0;
}
