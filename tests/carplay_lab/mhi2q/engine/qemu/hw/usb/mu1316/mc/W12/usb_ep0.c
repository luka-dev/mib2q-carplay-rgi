/* SPDX-License-Identifier: GPL-2.0-or-later
 * W12 EP0 standard-request core + MediaConnector evidence descriptors.
 * Request semantics: USB 2.0 chapter 9 (RECONSTRUCTED); values: live capture
 * (EXTRACTED) unless a comment says otherwise.
 */
#include "usb_ep0.h"

#include <stdio.h>
#include <string.h>

#define DT_DEVICE 1
#define DT_CONFIG 2
#define DT_STRING 3
#define DT_INTERFACE 4
#define DT_ENDPOINT 5

static int refuse(char *why, size_t n, const char *msg, const Mhi2qUsbSetup *s)
{
    snprintf(why, n, "%s (rt 0x%02x req 0x%02x wValue 0x%04x wIndex 0x%04x wLength %u)",
             msg, s->bmRequestType, s->bRequest, s->wValue, s->wIndex, s->wLength);
    return EP0_REFUSED;
}

/* the response FIFO is full: the visible refusal that replaces the
 * factory's unbounded (memory-bound) response list */
static int refuse_fifo_full(char *why, size_t n, const char *hint,
                            const Mhi2qUsbSetup *s, const UsbEp0 *e)
{
    char msg[160];

    snprintf(msg, sizeof(msg), "RNDIS response FIFO full (%u of %u entries): %s",
             (unsigned)e->rndis.queue_count, RNDIS_QUEUE_DEPTH, hint);
    return refuse(why, n, msg, s);
}

static void out(uint8_t *buf, uint16_t *actual, const Mhi2qUsbSetup *s,
                const uint8_t *src, size_t len)
{
    size_t n = len < s->wLength ? len : s->wLength;
    memcpy(buf, src, n);
    *actual = (uint16_t)n;
}

bool usb_ep0_init(UsbEp0 *e, const UsbEp0Desc *d, char *why, size_t whylen)
{
    memset(e, 0, sizeof(*e));
    e->d = d;
    if (d->device[0] != 18 || d->device[1] != DT_DEVICE || d->device[17] != 1 ||
        d->config_len < 9 || d->config_len > EP0_CFG_MAX ||
        d->config[0] != 9 || d->config[1] != DT_CONFIG || !d->config[5] ||
        (d->config[2] | d->config[3] << 8) != d->config_len) {
        snprintf(why, whylen, "%s: malformed device/config descriptor", d->name);
        return false;
    }
    e->n_if = d->config[4];
    if (!e->n_if || e->n_if > EP0_MAX_IF) {
        snprintf(why, whylen, "%s: interface count outside 1..%u", d->name, EP0_MAX_IF);
        return false;
    }
    uint32_t alternatives[EP0_MAX_IF][8] = { { 0 } };
    uint8_t endpoint_owner[32];
    memset(endpoint_owner, 0xff, sizeof(endpoint_owner));
    int current_if = -1;
    unsigned declared_eps = 0, found_eps = 0;
    uint32_t endpoint_seen = 0;
    for (unsigned off = 9; off < d->config_len;) {
        uint8_t len = d->config[off];
        if (len < 2 || off + len > d->config_len) {
            snprintf(why, whylen, "%s: config descriptor walk broken at %u", d->name, off);
            return false;
        }
        if (d->config[off + 1] == DT_INTERFACE) {
            if (len < 9 || (current_if >= 0 && declared_eps != found_eps)) {
                snprintf(why, whylen, "%s: incomplete interface/endpoint descriptor set", d->name);
                return false;
            }
            uint8_t ifn = d->config[off + 2], alt = d->config[off + 3];
            if (ifn >= e->n_if) {
                snprintf(why, whylen, "%s: interface %u out of range", d->name, ifn);
                return false;
            }
            uint32_t mask = UINT32_C(1) << (alt & 31);
            if (alternatives[ifn][alt / 32] & mask) {
                snprintf(why, whylen, "%s: duplicate interface alternative", d->name);
                return false;
            }
            alternatives[ifn][alt / 32] |= mask;
            current_if = ifn;
            declared_eps = d->config[off + 4];
            found_eps = 0;
            endpoint_seen = 0;
            if (alt > e->max_alt[ifn]) {
                e->max_alt[ifn] = alt;
            }
        } else if (d->config[off + 1] == DT_ENDPOINT) {
            if (len < 7 || current_if < 0) {
                snprintf(why, whylen, "%s: incomplete or unowned endpoint descriptor", d->name);
                return false;
            }
            uint8_t addr = d->config[off + 2];
            unsigned bit = (addr & 15) + ((addr & 0x80) ? 16 : 0);
            uint32_t mask = UINT32_C(1) << bit;
            if (!(addr & 15) || (addr & 0x70) || (endpoint_seen & mask) ||
                (endpoint_owner[bit] != 0xff && endpoint_owner[bit] != current_if)) {
                snprintf(why, whylen, "%s: invalid or conflicting endpoint address", d->name);
                return false;
            }
            endpoint_owner[bit] = (uint8_t)current_if;
            endpoint_seen |= mask;
            found_eps++;
        }
        off += len;
    }
    if (current_if >= 0 && declared_eps != found_eps) {
        snprintf(why, whylen, "%s: endpoint descriptor count mismatch", d->name);
        return false;
    }
    for (unsigned i = 0; i < e->n_if; i++) {
        if (!(alternatives[i][0] & 1)) {
            snprintf(why, whylen, "%s: interface %u lacks its default alternative", d->name, i);
            return false;
        }
    }
    for (unsigned i = 1; i < EP0_MAX_STR; i++) {
        if ((d->str[i] || (d->str_private_missing >> i & 1)) && !d->langid) {
            snprintf(why, whylen, "%s: string %u without LANGID", d->name, i);
            return false;
        }
    }
    /* the RNDIS control plane is an identity of the 05C6:F00E descriptor
     * table: no other table arms it, no caller input is needed */
    e->rndis.armed = d->name && !strcmp(d->name, "rndis-qc");
    static const uint8_t rndis_mac[6] =       /* EXTRACTED usbdc_init.sh 27 */
        { 0x00, 0x02, 0x00, 0x00, 0x00, 0x02 };
    memcpy(e->rndis.mac, rndis_mac, sizeof(rndis_mac));
    /* EXTRACTED usbrndis_parse_descriptors_data 0x6a34: dev+0x840 (the
     * pad-byte modulus and TX bus cap identity) is the wMaxPacketSize of
     * the data interface's bulk IN endpoint as the armed table lists it.
     * Bytes win: at full speed the factory table lists no IN bulk data
     * endpoint (its "Data In" descriptor carries bEndpointAddress 0x03,
     * direction bit clear), so data_in_maxpkt stays 0 there. */
    for (unsigned off = 9; off < d->config_len; off += d->config[off]) {
        const uint8_t *p = d->config + off;
        if (p[1] == DT_ENDPOINT && p[0] >= 7 && (p[3] & 3) == 2 && (p[2] & 0x80)) {
            e->rndis.data_in_maxpkt = p[4] | p[5] << 8;
        }
    }
    usb_ep0_reset(e);
    return true;
}

void usb_ep0_reset(UsbEp0 *e)
{
    e->addr = 0;
    e->config = 0;
    memset(e->alt, 0, sizeof(e->alt));
    e->remote_wakeup = false;
    e->halted = 0;
    /* USB reset also tears the RNDIS control session down (the factory
     * dispatcher routes a device detach through the same halt path); the
     * armed identity (descriptor set), the EXTRACTED mac and the armed
     * data-in max packet stay. */
    e->rndis.initialized = false;
    e->rndis.halted = false;
    e->rndis.packet_filter = 0;
    e->rndis.queue_head = 0;
    e->rndis.queue_count = 0;
    e->rndis.host_max_xfer = 0;
    e->rndis.notify_pending = 0;
}

static int halt_bit(uint8_t ep)
{
    return (ep & 0xf) + (ep & 0x80 ? 16 : 0);
}

/* Descriptor membership, not the largest observed alternative number, is
 * the authority for SET_INTERFACE (USB2.0 9.4.10). No absent setting is
 * manufactured between two existing alternative values. */
static bool interface_alternative(const UsbEp0 *e, unsigned interface, unsigned alt)
{
    for (unsigned off = 9; off < e->d->config_len; off += e->d->config[off]) {
        const uint8_t *p = e->d->config + off;
        if (p[1] == DT_INTERFACE && p[2] == interface && p[3] == alt) {
            return true;
        }
    }
    return false;
}

static uint32_t interface_endpoints(const UsbEp0 *e, unsigned interface)
{
    int owner = -1;
    uint32_t mask = 0;
    for (unsigned off = 9; off < e->d->config_len; off += e->d->config[off]) {
        const uint8_t *p = e->d->config + off;
        if (p[1] == DT_INTERFACE) {
            owner = p[2];
        } else if (p[1] == DT_ENDPOINT && owner == (int)interface) {
            mask |= UINT32_C(1) << halt_bit(p[2]);
        }
    }
    return mask;
}

/* Active descriptor is the authority for endpoint feature support. In
 * particular an ISO endpoint never halts (USB2 5.6.5), even if another
 * alternative reuses the address for an interrupt/bulk endpoint. */
static int endpoint_type(const UsbEp0 *e, uint8_t addr)
{
    int owner = -1, alt = -1;
    if (!e->config) {
        return -1;
    }
    for (unsigned off = 9; off < e->d->config_len; off += e->d->config[off]) {
        const uint8_t *p = e->d->config + off;
        if (p[1] == DT_INTERFACE) {
            owner = p[2];
            alt = p[3];
        } else if (p[1] == DT_ENDPOINT && p[2] == addr && owner >= 0 &&
                   e->alt[owner] == alt) {
            return p[3] & 3;
        }
    }
    return -1;
}

bool usb_ep0_ep_active(const UsbEp0 *e, uint8_t addr)
{
    const UsbEp0Desc *d = e->d;
    int cur_if = -1, cur_alt = -1;

    if (!e->config) {
        return false;
    }
    for (unsigned off = 9; off < d->config_len; off += d->config[off]) {
        const uint8_t *p = &d->config[off];
        if (p[1] == DT_INTERFACE) {
            cur_if = p[2];
            cur_alt = p[3];
        } else if (p[1] == DT_ENDPOINT && p[2] == addr && cur_if >= 0 &&
                   e->alt[cur_if] == cur_alt) {
            return true;
        }
    }
    return false;
}

static bool ep_valid(const UsbEp0 *e, uint16_t idx)
{
    if (idx & ~0x008fu) {
        return false; /* Reserved/high index bits cannot alias a known EP. */
    }
    return (idx & 0x7f) == 0 ? !(idx & ~0x80) : usb_ep0_ep_active(e, (uint8_t)idx);
}

static int get_descriptor(UsbEp0 *e, const Mhi2qUsbSetup *s, uint8_t *buf,
                          uint16_t *actual, char *why, size_t n)
{
    const UsbEp0Desc *d = e->d;
    uint8_t type = s->wValue >> 8, idx = s->wValue & 0xff;
    uint8_t tmp[2 + 2 * 126];

    switch (type) {
    case DT_DEVICE:
        if (idx || s->wIndex) {
            return refuse(why, n, "device descriptor with index/LANGID not evidenced", s);
        }
        out(buf, actual, s, d->device, 18);
        return EP0_ACK;
    case DT_CONFIG:
        if (s->wIndex) {
            return refuse(why, n, "configuration descriptor with LANGID not evidenced", s);
        }
        if (idx >= d->device[17]) {
            return EP0_STALL;              /* bNumConfigurations = 1 */
        }
        out(buf, actual, s, d->config, d->config_len);
        return EP0_ACK;
    case DT_STRING:
        if (!d->langid) {
            return EP0_STALL;              /* EXTRACTED: "No string descriptors" */
        }
        if (idx == 0) {
            tmp[0] = 4;
            tmp[1] = DT_STRING;
            tmp[2] = d->langid & 0xff;
            tmp[3] = d->langid >> 8;
            out(buf, actual, s, tmp, 4);
            return EP0_ACK;
        }
        if (s->wIndex != d->langid) {
            return refuse(why, n, "string request for a LANGID the device does not list", s);
        }
        if (idx < EP0_MAX_STR && d->str[idx]) {
            size_t len = strlen(d->str[idx]);
            if (len > 126) {
                len = 126;
            }
            tmp[0] = (uint8_t)(2 + 2 * len);
            tmp[1] = DT_STRING;
            for (size_t i = 0; i < len; i++) {
                tmp[2 + 2 * i] = (uint8_t)d->str[idx][i];
                tmp[3 + 2 * i] = 0;
            }
            out(buf, actual, s, tmp, tmp[0]);
            return EP0_ACK;
        }
        if (idx < EP0_MAX_STR && (d->str_private_missing >> idx & 1)) {
            return refuse(why, n, "string value is a private local input that was not "
                          "provided (property serial)", s);
        }
        return refuse(why, n, "string index not present in the evidence", s);
    default:
        /* DEVICE_QUALIFIER, OTHER_SPEED, BOS, ...: not in the capture */
        return refuse(why, n, "descriptor type not evidenced for this device", s);
    }
}

/* ------------------------------------------------------------------ */
/* RNDIS control plane (MAIN118): SEND_ENCAPSULATED_COMMAND 0x21/0x00 and
 * GET_ENCAPSULATED_RESPONSE 0xa1/0x01 of the 05C6:F00E function.
 *
 * EXTRACTED from the factory devn-usbrndis-device.so (QNX io-pkt RNDIS
 * function driver, sha 3e070b96...; dynsym + decompile, pins in
 * evidence/work-packages/W12/main118-w12.json):
 *   usbrndis_control_write_request  - dispatch on MessageType 2/3/4/5/6/7/8,
 *     gates: received >= 12, MessageLength <= received, MessageLength
 *     shorter than the fixed header -> visible error;
 *   usbrndis_initialize_msg         - INITIALIZE length must be exactly 24,
 *     INITIALIZE_CMPLT = {0x80000002, 52, RequestId, SUCCESS, Major 1,
 *     Minor 1, DeviceFlags 1 (RNDIS_DF_CONNECTIONLESS), Medium 802.3,
 *     MaxPacketsPerMessage dev+0x79c (default 1, option rndis_max_pkts),
 *     MaxTransferSize 0x4000, PacketAlignmentFactor 3, AFList 0/0};
 *   usbrndis_query_msg              - QUERY_CMPLT = {0x80000004, 24 + n,
 *     RequestId, status, n, n ? 16 : 0, payload}; unsupported OIDs answer
 *     RNDIS_STATUS_NOT_SUPPORTED (0xc00000bb) with no payload;
 *     OID_GEN_SUPPORTED_LIST answers the static table rndis_supported_oids
 *     (dynsym 0x101e8, 116 bytes = 29 OIDs, reproduced below);
 *     OID_802_3_PERMANENT_ADDRESS and OID_802_3_CURRENT_ADDRESS both copy
 *     6 bytes from dev+0x8c0; OID_GEN_CURRENT_PACKET_FILTER copies the
 *     value stored at dev+0x8c8;
 *   usbrndis_set_msg                - SET_CMPLT = {0x80000005, 16,
 *     RequestId, status}; length/offset bounds failures complete with
 *     RNDIS_STATUS_INVALID_DATA (0xc0010015); OID_GEN_CURRENT_PACKET_FILTER
 *     stores the 4-byte value (usbrndis_set_packet_filter: length 4 only,
 *     any value); OID_802_3_MULTICAST_LIST completes SUCCESS; every other
 *     OID completes RNDIS_STATUS_NOT_SUPPORTED;
 *   dev+0x8c0 comes from the rndis_mac= mount option (option table index
 *     12), which usbdc_init.sh line 27 sets to 000200000002; the driver
 *     QNX_usage text says "Interface address of the controller reported to
 *     host".  Both reported OIDs therefore answer 00:02:00:00:00:02.
 * MAIN121 (the same binary, same method):
 *   usbrndis_control_write_request dispatches the full recorded switch:
 *     HALT 3 (0x5d34) answers NO RNDIS completion - the status stage only
 *       (usbrndis_control_status 0x447c) - and calls usbrndis_device_halt
 *       0x4134, which sets the halt flag dev+0x14 |= 0x2000, flushes the
 *       TX queue and aborts the data pipes; the response queue and the
 *       negotiated MaxTransferSize persist, and the next INITIALIZE
 *       clears the halt flag (0x5be8) and re-arms receive;
 *     RESET 6 (usbrndis_reset_msg 0x5208) first clears the response queue
 *       (usbrndis_clear_response_queue 0x4c4c) and then enqueues the
 *       16-byte RESET_CMPLT {0x80000006, 16, Status 0, AddressingReset 0};
 *       the RequestId is not echoed (the completion has no such field);
 *     KEEPALIVE 8 (usbrndis_keepalive_msg 0x5178) enqueues the 16-byte
 *       KEEPALIVE_CMPLT {0x80000008, 16, RequestId echo (m+8), Status 0};
 *     host type 7 (0x5d94) is reinterpreted as
 *       usbrndis_link_status_change(dev, !halted): the current link state
 *       is enqueued as a REMOTE_NDIS_INDICATE_STATUS_MSG;
 *   usbrndis_link_status_change 0x59bc: UP answers
 *       RNDIS_STATUS_MEDIA_CONNECT 0x4001000B, DOWN answers
 *       RNDIS_STATUS_MEDIA_DISCONNECT 0x4001000C; both go through
 *       usbrndis_indicate_status_msg 0x5920: the 20-byte message
 *       {7, 20, status, 0, 0} is enqueued AND RESPONSE_AVAILABLE is
 *       raised by the callee itself (0x59a4).  usbrndis_initialize_msg
 *       emits MEDIA_CONNECT this way after every INITIALIZE completion
 *       (0x5bd4..0x5bf8: clear halt, initialize receive, link up), so the
 *       queue after INITIALIZE holds [INITIALIZE_CMPLT,
 *       INDICATE(MEDIA_CONNECT)] and two RESPONSE_AVAILABLE events exist;
 *   usbrndis_vendor_request 0x4638 raises exactly one RESPONSE_AVAILABLE
 *       per processed SEND (dispatch OK, status OK, OUT direction) when
 *       the queue head dev+0x8cc is non-empty - HALT therefore raises one
 *       only while undrained responses remain;
 *   usbrndis_enqueue_response 0x50f0: the response FIFO is a doubly-
 *       linked list, head dev+0x8cc, tail dev+0x8d0, count dev+0x7f8,
 *       one usbd_alloc per entry with no capacity constant (memory-
 *       bound); the model replaces unbounded growth with
 *       RNDIS_QUEUE_DEPTH and refuses visibly at overflow.
 * REFERENCE (RNDIS specification rev 1.0, open document): message layouts
 * and the offsets relative to the RequestId field.  The model gates QUERY
 * at MessageLength >= 16 (it must hold the Oid); the factory driver reads
 * past shorter messages from its own oversized buffer, which the model
 * refuses instead.  Unknown message types refuse visibly, exactly as the
 * factory dispatcher's default case does.
 */
#define RNDIS_INITIALIZE_MSG 0x00000002u
#define RNDIS_HALT_MSG 0x00000003u
#define RNDIS_QUERY_MSG 0x00000004u
#define RNDIS_SET_MSG 0x00000005u
#define RNDIS_RESET_MSG 0x00000006u
#define RNDIS_INDICATE_STATUS_MSG 0x00000007u
#define RNDIS_KEEPALIVE_MSG 0x00000008u

#define RNDIS_INITIALIZE_CMPLT 0x80000002u
#define RNDIS_QUERY_CMPLT 0x80000004u
#define RNDIS_SET_CMPLT 0x80000005u
#define RNDIS_RESET_CMPLT 0x80000006u
#define RNDIS_KEEPALIVE_CMPLT 0x80000008u

#define RNDIS_STATUS_SUCCESS 0x00000000u
#define RNDIS_STATUS_MEDIA_CONNECT 0x4001000bu   /* EXTRACTED 0x5a00 */
#define RNDIS_STATUS_MEDIA_DISCONNECT 0x4001000cu /* EXTRACTED 0x5a2c */
#define RNDIS_STATUS_NOT_SUPPORTED 0xc00000bbu  /* EXTRACTED DAT_00005414/582c */
#define RNDIS_STATUS_INVALID_DATA 0xc0010015u   /* EXTRACTED DAT_00005404 */

#define OID_GEN_SUPPORTED_LIST 0x00010101u
#define OID_GEN_CURRENT_PACKET_FILTER 0x0001010eu
#define OID_802_3_PERMANENT_ADDRESS 0x01010101u
#define OID_802_3_CURRENT_ADDRESS 0x01010102u
#define OID_802_3_MULTICAST_LIST 0x01010103u

/* EXTRACTED rndis_supported_oids (dynsym, 29 NDIS OIDs, factory order) */
static const uint32_t rndis_supported_oids[29] = {
    0x00010101, 0x00010102, 0x00010103, 0x00010104,  /* GEN_SUPPORTED_LIST,
                                                        HARDWARE_STATUS,
                                                        MEDIA_SUPPORTED,
                                                        MEDIA_IN_USE */
    0x00010106, 0x00010107,                          /* MAXIMUM_FRAME_SIZE,
                                                        LINK_SPEED */
    0x0001010a, 0x0001010b,                          /* TRANSMIT/RECEIVE
                                                        BLOCK_SIZE */
    0x0001010c, 0x0001010d,                          /* VENDOR_ID,
                                                        VENDOR_DESCRIPTION */
    0x00010116,                                      /* VENDOR_DRIVER_VERSION */
    0x0001010e,                                      /* CURRENT_PACKET_FILTER */
    0x00010111, 0x00010114, 0x00010115,              /* MAXIMUM_TOTAL_SIZE,
                                                        MEDIA_CONNECT_STATUS,
                                                        MAXIMUM_SEND_PACKETS */
    0x00010202,                                      /* GEN_PHYSICAL_MEDIUM */
    0x00020101, 0x00020102, 0x00020103, 0x00020104,  /* GEN_XMIT_OK, RCV_OK,
                                                        XMIT_ERROR, RCV_ERROR */
    0x00020105,                                      /* GEN_RCV_NO_BUFFER */
    0x01010101, 0x01010102, 0x01010103, 0x01010104,  /* 802_3 PERMANENT/CURRENT
                                                        ADDRESS, MULTICAST_LIST,
                                                        MAXIMUM_LIST_SIZE */
    0x01010105,                                      /* 802_3 MAC_OPTIONS */
    0x01020101, 0x01020102, 0x01020103,              /* 802_3 RCV_ERROR_
                                                        ALIGNMENT, XMIT_ONE_
                                                        COLLISION, XMIT_MORE_
                                                        COLLISIONS */
};

static uint32_t le32(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

/* Queue a completion for GET_ENCAPSULATED_RESPONSE.  MAIN121: the model
 * keeps a FIFO in dequeue order - the EXTRACTED factory queue is a
 * doubly-linked list (head dev+0x8cc, tail dev+0x8d0, count dev+0x7f8,
 * usbrndis_enqueue_response 0x50f0) appended in completion order and
 * drained from the head (usbrndis_get_encapsulated_response 0x4f68 pops
 * the head node).  The factory has no capacity constant (one usbd_alloc
 * per entry, memory-bound); the model bound RNDIS_QUEUE_DEPTH replaces
 * unbounded growth and a full queue refuses visibly. */
static bool rndis_queue(UsbEp0 *e, const uint8_t *msg, uint16_t len)
{
    unsigned tail;

    if (e->rndis.queue_count >= RNDIS_QUEUE_DEPTH || len > RNDIS_MSG_MAX) {
        return false;
    }
    tail = (e->rndis.queue_head + e->rndis.queue_count) % RNDIS_QUEUE_DEPTH;
    memcpy(e->rndis.queue[tail], msg, len);
    e->rndis.queue_len[tail] = len;
    e->rndis.queue_count++;
    return true;
}

/* clear the FIFO: usbrndis_clear_response_queue 0x4c4c frees every entry
 * and resets the dev+0x7f8 count to 0 */
static void rndis_queue_clear(UsbEp0 *e)
{
    e->rndis.queue_head = 0;
    e->rndis.queue_count = 0;
}

unsigned usb_ep0_rndis_response_depth(const UsbEp0 *e)
{
    return e->rndis.armed ? e->rndis.queue_count : 0;
}

static int rndis_get_response(UsbEp0 *e, const Mhi2qUsbSetup *s, uint8_t *buf,
                              uint16_t *actual, char *why, size_t n)
{
    (void)why;
    (void)n;
    if (!e->rndis.queue_count) {
        /* EXTRACTED usbrndis_get_encapsulated_response 0x4ff0: an empty
         * queue answers a one-byte 0x00 (v12 = 0, length 1) instead of
         * stalling; the open RNDIS spec words the same requirement ("...
         * it should return a one-byte packet set to 0x00").  MAIN118 had
         * modelled this as zero length; MAIN120 corrects it to the
         * recorded byte. */
        static const uint8_t zero = 0;
        out(buf, actual, s, &zero, 1);
        return EP0_ACK;
    }
    out(buf, actual, s, e->rndis.queue[e->rndis.queue_head],
        e->rndis.queue_len[e->rndis.queue_head]);
    /* pop the head (0x4f7c..0x4f90 unlink); consumed - a truncated
     * wLength still consumes it (the message was sent) */
    e->rndis.queue_head =
        (e->rndis.queue_head + 1) % RNDIS_QUEUE_DEPTH;
    e->rndis.queue_count--;
    return EP0_ACK;
}

/* EXTRACTED usbrndis_link_status_change 0x59bc + usbrndis_indicate_status_
 * msg 0x5920: enqueue the 20-byte REMOTE_NDIS_INDICATE_STATUS_MSG
 * {7, 20, MEDIA_CONNECT 0x4001000B (up) / MEDIA_DISCONNECT 0x4001000C,
 * StatusBufferLength 0, StatusBufferOffset 0} and raise RESPONSE_AVAILABLE
 * from the callee itself (0x59a4 calls usbrndis_inform_response_available
 * unconditionally after the enqueue attempt).  A full FIFO returns false
 * here (the visible refusal to the caller); the notification is still
 * raised - the model's FIFO-full refusal corresponds to the factory path
 * where usbrndis_enqueue_response cannot allocate its list node and
 * 0x59a4 runs anyway. */
static bool rndis_indicate_status(UsbEp0 *e, bool up)
{
    uint8_t m[20];

    put_le32(m, RNDIS_INDICATE_STATUS_MSG);
    put_le32(m + 4, 20);
    put_le32(m + 8, up ? RNDIS_STATUS_MEDIA_CONNECT
                       : RNDIS_STATUS_MEDIA_DISCONNECT);
    put_le32(m + 12, 0);
    put_le32(m + 16, 0);
    e->rndis.notify_pending++;     /* EXTRACTED 0x59a4 raise */
    return rndis_queue(e, m, sizeof(m));
}

bool usb_ep0_rndis_link_status(UsbEp0 *e, bool up, char *why, size_t whylen)
{
    if (!e->rndis.armed) {
        snprintf(why, whylen, "rndis control plane is not armed on this "
                 "descriptor table");
        return false;
    }
    if (!rndis_indicate_status(e, up)) {
        snprintf(why, whylen, "RNDIS response FIFO full (%u of %u entries): "
                 "the model refuses visibly instead of growing without "
                 "bound (the factory queue is memory-bound with no "
                 "capacity constant)", RNDIS_QUEUE_DEPTH, RNDIS_QUEUE_DEPTH);
        return false;
    }
    return true;
}

/* INITIALIZE_CMPLT with the EXTRACTED device constants (dev+0x79c default,
 * dev+0x50 medium default, literal 0x4000, literal alignment 3) */
static void rndis_fill_initialize_cmplt(uint8_t *m, uint32_t rid)
{
    static const uint32_t f[13] = {
        RNDIS_INITIALIZE_CMPLT, 52, 0, RNDIS_STATUS_SUCCESS,
        1, 1,                     /* MajorVersion, MinorVersion */
        1,                        /* DeviceFlags RNDIS_DF_CONNECTIONLESS */
        0,                        /* Medium RNDIS_MEDIUM_802_3 */
        1,                        /* MaxPacketsPerMessage */
        0x4000,                   /* MaxTransferSize */
        3,                        /* PacketAlignmentFactor (8 bytes) */
        0, 0,                     /* AFListOffset, AFListSize */
    };

    memcpy(m, f, sizeof(f));
    put_le32(m + 8, rid);
}

static int rndis_initialize(UsbEp0 *e, const Mhi2qUsbSetup *s, const uint8_t *m,
                            uint32_t mlen, char *why, size_t n)
{
    uint8_t cmplt[52];

    if (mlen != 24) {              /* EXTRACTED factory gate (param_3 == 0x18) */
        return refuse(why, n, "REMOTE_NDIS_INITIALIZE_MSG length must be "
                      "exactly 24 (factory devn-usbrndis-device.so answers "
                      "nothing else)", s);
    }
    /* MODEL capacity policy: reserve both replies before beginning this
     * host command. The factory list has no fixed bound; this avoids a
     * partial INITIALIZE completion/state change when only one model slot
     * remains. Refusal preserves the full session and notification state. */
    if (e->rndis.queue_count > RNDIS_QUEUE_DEPTH - 2) {
        return refuse_fifo_full(why, n, "INITIALIZE needs two free response "
                                "slots (completion and link indication)", s, e);
    }
    rndis_fill_initialize_cmplt(cmplt, le32(m + 8));
    if (!rndis_queue(e, cmplt, sizeof(cmplt))) {
        return refuse_fifo_full(why, n, "the host must drain GET_ENCAPSULATED_"
                                "RESPONSE first", s, e);
    }
    /* EXTRACTED usbrndis_initialize_msg 0x5af0: dev+0x8b8 = the host
     * MaxTransferSize capped at 0x4000 - the data-plane bus-message cap */
    e->rndis.host_max_xfer = le32(m + 20);
    if (e->rndis.host_max_xfer > 0x4000u) {
        e->rndis.host_max_xfer = 0x4000u;
    }
    e->rndis.initialized = true;
    /* EXTRACTED 0x5bd4..0x5bf8 (every INITIALIZE, not only the first):
     * clear the halt flag dev+0x14 &= ~0x2000, re-arm receive
     * (usbrndis_initialize_receive) and report the link up through
     * usbrndis_link_status_change(dev, 1) - the INDICATE enters the FIFO
     * behind this completion and raises its own RESPONSE_AVAILABLE */
    e->rndis.halted = false;
    rndis_indicate_status(e, true);
    return EP0_ACK;
}

/* EXTRACTED dispatcher case 3 (0x5d34) + usbrndis_device_halt 0x4134:
 * HALT answers NO RNDIS completion; the halt flag dev+0x14 |= 0x2000 is
 * set, the TX queue is flushed and the data pipes are aborted.  The
 * response queue and the negotiated MaxTransferSize persist (the factory
 * clears neither), and the pending-response notification logic of
 * usbrndis_vendor_request still applies afterwards. */
static int rndis_halt(UsbEp0 *e)
{
    e->rndis.halted = true;
    return EP0_ACK;
}

/* EXTRACTED usbrndis_reset_msg 0x5208: clear the response queue first
 * (0x525c -> usbrndis_clear_response_queue), then enqueue the 16-byte
 * RESET_CMPLT {0x80000006, 16, Status 0 (SUCCESS), AddressingReset 0}.
 * The RequestId of the RESET message is not echoed - the completion has
 * no RequestId field (0x5268/0x526c write literal zeros).  Nothing else
 * changes: the factory reset handler touches neither the halt flag nor
 * the packet filter nor the negotiated cap. */
static int rndis_reset(UsbEp0 *e, const Mhi2qUsbSetup *s, char *why, size_t n)
{
    uint8_t cmplt[16];

    rndis_queue_clear(e);
    put_le32(cmplt, RNDIS_RESET_CMPLT);
    put_le32(cmplt + 4, 16);
    put_le32(cmplt + 8, RNDIS_STATUS_SUCCESS);
    put_le32(cmplt + 12, 0);       /* AddressingReset: no re-set needed */
    if (!rndis_queue(e, cmplt, sizeof(cmplt))) {
        return refuse_fifo_full(why, n, "the model refuses visibly instead of "
                                "growing without bound", s, e);
    }
    return EP0_ACK;
}

/* EXTRACTED usbrndis_keepalive_msg 0x5178: enqueue the 16-byte
 * KEEPALIVE_CMPLT {0x80000008, 16, RequestId echo (message+8), Status 0}.
 * No state changes. */
static int rndis_keepalive(UsbEp0 *e, const uint8_t *m,
                           const Mhi2qUsbSetup *s, char *why, size_t n)
{
    uint8_t cmplt[16];

    put_le32(cmplt, RNDIS_KEEPALIVE_CMPLT);
    put_le32(cmplt + 4, 16);
    put_le32(cmplt + 8, le32(m + 8));          /* RequestId echo */
    put_le32(cmplt + 12, RNDIS_STATUS_SUCCESS);
    if (!rndis_queue(e, cmplt, sizeof(cmplt))) {
        return refuse_fifo_full(why, n, "the model refuses visibly instead of "
                                "growing without bound", s, e);
    }
    return EP0_ACK;
}

static int rndis_query(UsbEp0 *e, const Mhi2qUsbSetup *s, const uint8_t *m,
                       uint32_t mlen, char *why, size_t n)
{
    uint32_t oid = le32(m + 12);
    uint8_t cmplt[24 + sizeof(rndis_supported_oids)];
    uint32_t status = RNDIS_STATUS_SUCCESS;
    const uint8_t *src = NULL;
    uint16_t len = 0;

    if (mlen < 16) {               /* the Oid field must be received */
        return refuse(why, n, "REMOTE_NDIS_QUERY_MSG shorter than its Oid "
                      "field (the model refuses what the factory driver "
                      "reads past)", s);
    }
    if (oid == OID_GEN_SUPPORTED_LIST) {
        src = (const uint8_t *)rndis_supported_oids;
        len = sizeof(rndis_supported_oids);
    } else if (oid == OID_802_3_PERMANENT_ADDRESS ||
               oid == OID_802_3_CURRENT_ADDRESS) {
        /* EXTRACTED: both copy dev+0x8c0, the rndis_mac option buffer */
        src = e->rndis.mac;
        len = sizeof(e->rndis.mac);
    } else if (oid == OID_GEN_CURRENT_PACKET_FILTER) {
        /* EXTRACTED: copies dev+0x8c8 */
        put_le32(cmplt + 24, e->rndis.packet_filter);
        len = 4;
    } else {
        /* listed OIDs without a recorded value source complete as visible
         * failures, not as manufactured values */
        status = RNDIS_STATUS_NOT_SUPPORTED;
    }
    put_le32(cmplt, RNDIS_QUERY_CMPLT);
    put_le32(cmplt + 4, 24 + len);
    put_le32(cmplt + 8, le32(m + 8));          /* RequestId echo */
    put_le32(cmplt + 12, status);
    put_le32(cmplt + 16, len);                 /* InformationBufferLength */
    put_le32(cmplt + 20, len ? 16 : 0);        /* offset from RequestId */
    if (src) {
        memcpy(cmplt + 24, src, len);
    }
    if (!rndis_queue(e, cmplt, (uint16_t)(24 + len))) {
        return refuse_fifo_full(why, n, "the host must drain GET_ENCAPSULATED_"
                                "RESPONSE first", s, e);
    }
    return EP0_ACK;
}

static int rndis_set(UsbEp0 *e, const Mhi2qUsbSetup *s, const uint8_t *m,
                     uint32_t mlen, char *why, size_t n)
{
    uint32_t oid = le32(m + 12), blen = le32(m + 16), boff = le32(m + 20);
    uint32_t status = RNDIS_STATUS_SUCCESS;
    uint8_t cmplt[16];
    const uint8_t *val;

    if (mlen < 28) {               /* EXTRACTED factory gate (param_3 > 0x1b) */
        return refuse(why, n, "REMOTE_NDIS_SET_MSG length must exceed 27 "
                      "(factory devn-usbrndis-device.so answers nothing "
                      "else)", s);
    }
    val = m + 8 + boff;
    /* EXTRACTED factory bounds (usbrndis_set_msg): the information buffer
     * must start at msg+28 (offset 20 from RequestId: buf >= msg+0x1c AND
     * buf+blen <= msg+0x1c+blen) and end within the received message
     * (msg+0x1c+blen <= received; the dispatcher bounds mlen by received).
     * A violated bound still completes, with INVALID_DATA. */
    if (blen && (boff != 20 || 28 + blen > mlen)) {
        status = RNDIS_STATUS_INVALID_DATA;
    } else if (oid == OID_GEN_CURRENT_PACKET_FILTER) {
        if (blen == 4) {           /* EXTRACTED set_packet_filter gate */
            e->rndis.packet_filter = le32(val);
        } else {
            status = RNDIS_STATUS_INVALID_DATA;
        }
    } else if (oid != OID_802_3_MULTICAST_LIST) {
        /* EXTRACTED: only these two SET OIDs are accepted; everything else
         * completes NOT_SUPPORTED (a protocol-visible failure) */
        status = RNDIS_STATUS_NOT_SUPPORTED;
    }
    put_le32(cmplt, RNDIS_SET_CMPLT);
    put_le32(cmplt + 4, 16);
    put_le32(cmplt + 8, le32(m + 8));          /* RequestId echo */
    put_le32(cmplt + 12, status);
    if (!rndis_queue(e, cmplt, sizeof(cmplt))) {
        return refuse_fifo_full(why, n, "the host must drain GET_ENCAPSULATED_"
                                "RESPONSE first", s, e);
    }
    return EP0_ACK;
}

/* SEND_ENCAPSULATED_COMMAND data stage: buf holds the wLength received
 * bytes (the wrapper copies the OUT packet before the call).  MAIN121:
 * the full recorded factory dispatch - HALT 3, RESET 6, host type 7 and
 * KEEPALIVE 8 - replaces the MAIN118 "not modelled" refusal. */
static int rndis_command(UsbEp0 *e, const Mhi2qUsbSetup *s, const uint8_t *buf,
                         char *why, size_t n)
{
    uint32_t type, mlen;
    int r;

    if (s->wLength < 12) {
        return refuse(why, n, "encapsulated command shorter than the 12-byte "
                      "RNDIS message header", s);
    }
    type = le32(buf);
    mlen = le32(buf + 4);
    if (mlen < 12 || mlen > s->wLength) {
        return refuse(why, n, "RNDIS MessageLength exceeds the received "
                      "control data", s);
    }
    switch (type) {
    case RNDIS_INITIALIZE_MSG:
        r = rndis_initialize(e, s, buf, mlen, why, n);
        break;
    case RNDIS_HALT_MSG:
        r = rndis_halt(e);
        break;
    case RNDIS_QUERY_MSG:
        r = rndis_query(e, s, buf, mlen, why, n);
        break;
    case RNDIS_SET_MSG:
        r = rndis_set(e, s, buf, mlen, why, n);
        break;
    case RNDIS_RESET_MSG:
        r = rndis_reset(e, s, why, n);
        break;
    case RNDIS_INDICATE_STATUS_MSG:
        /* EXTRACTED dispatcher case 7 (0x5d94): a host-sent type 7 is
         * reinterpreted as usbrndis_link_status_change(dev, !halted) -
         * the current link state becomes an INDICATE in the FIFO
         * (which also raises its own RESPONSE_AVAILABLE) */
        /* MODEL bound: reserve this command's one response before the
         * indication's unconditional notification raise. Unlike the caller
         * API's modeled allocation-failure path, a bounded host command
         * refuses atomically and cannot silently lose its response. */
        if (e->rndis.queue_count >= RNDIS_QUEUE_DEPTH) {
            return refuse_fifo_full(why, n, "host link-status command needs "
                                    "one free response slot", s, e);
        }
        rndis_indicate_status(e, !e->rndis.halted);
        r = EP0_ACK;
        break;
    case RNDIS_KEEPALIVE_MSG:
        r = rndis_keepalive(e, buf, s, why, n);
        break;
    default:
        return refuse(why, n, "RNDIS message type not modelled (the factory "
                      "dispatcher records only types 2, 3, 4, 5, 6, 7 and 8; "
                      "its default case answers the same way)", s);
    }
    if (r == EP0_ACK && e->rndis.queue_count) {
        /* EXTRACTED usbrndis_vendor_request 0x4638: after a processed
         * SEND_ENCAPSULATED_COMMAND (dispatch OK, control status OK, OUT
         * direction) with a non-empty queue head (dev+0x8cc) the driver
         * raises RESPONSE_AVAILABLE (usbrndis_inform_response_available
         * 0x587c).  HALT enqueues nothing, so it raises one only while
         * undrained responses remain. */
        e->rndis.notify_pending++;
    }
    return r;
}

/* ------------------------------------------------------------------ */
/* RNDIS data plane (MAIN120): REMOTE_NDIS_PACKET_MSG over the bulk data
 * endpoints and the RESPONSE_AVAILABLE notification over the 0x81
 * interrupt endpoint of the 05C6:F00E function.
 *
 * EXTRACTED from the same factory devn-usbrndis-device.so binary (sha
 * 3e070b96...; the MAIN118 pins carry over, the new ones go to
 * evidence/work-packages/W12/main120-w12.json):
 *   usbrndis_send 0x5e3c (device -> host encapsulation):
 *     - header 44 bytes; MessageType 1, MessageLength, DataOffset 36
 *       (data at msg+44), DataLength = frame length; the seven remaining
 *       header dwords (OOB/per-packet/VcHandle/Reserved) are never written
 *       by the driver - the model sends zeros, which is what the spec
 *       requires for a connectionless 802.3 packet and what a fresh
 *       0x4000 bus buffer (usbrndis_alloc_upkts) contains;
 *     - MessageLength = (dev+0x792 + 44 + len) & ~dev+0x792: the alignment
 *       mask dev+0x792 is written once by usbrndis_alloc_dev (0x7a70) and
 *       stays 0 - the factory configuration sends no alignment padding;
 *     - MaxPacketsPerMessage dev+0x79c (default 1): one packet per bus
 *       message (the factory mount line sets no rndis_max_pkts option);
 *     - cap: the running total must stay <= dev+0x8b8, which
 *       usbrndis_initialize_msg (0x5af0) sets to the host MaxTransferSize
 *       capped at 0x4000; an over-cap packet is not sent (send loop breaks,
 *       send returns 2 with nothing transmitted);
 *     - if the finished total is an exact multiple of the bulk IN
 *       wMaxPacketSize (dev+0x840), one 0x00 pad byte is appended after
 *       the message so the final bus packet is short instead of relying on
 *       an automatic ZLP.
 *   usbrndis_rcv_cbf 0x47a4 (host -> device de-encapsulation), one walk per
 *   received bulk transfer:
 *     - walk while remaining > 44 and remaining < 0x4000 (the receive URB
 *       size dev+0x7a0; a transfer of exactly the buffer size stops the
 *       walk after zero packets);
 *     - per message: MessageType must be exactly 1; data pointer =
 *       buf + DataOffset + 8 (spec: offsets are relative to the start of
 *       the DataOffset field); DataOffset must be >= 36 (the factory
 *       pointer check data >= buf+44); DataLength must be <= 1514
 *       (dev+0x8f4 + 14, where usbrndis_initialize_msg sets dev+0x8f4 =
 *       dev+0x24 and usbrndis_register_device 0x6c24 fixes that MTU at
 *       1500, clamp 9000); data + DataLength must end within
 *       min(MessageLength, remaining); host multipacket messages (padded
 *       to the device PacketAlignmentFactor per the spec) are consumed by
 *       MessageLength, so the padding is transparent;
 *     - a violated check logs "invalid RNDIS packet message" and stops the
 *       walk: the rest of the transfer is dropped, frames already parsed
 *       stay delivered;
 *     - the parsed frames are chained and handed to io-pkt after the walk
 *       (the model calls frame_cb per frame during the walk);
 *     - the multicast/broadcast frame counters (dev+0x6dc/0x6e4) are
 *       statistics only and are not carried by this model.
 *   RESPONSE_AVAILABLE (0x81 interrupt endpoint):
 *     - raised after every SEND_ENCAPSULATED_COMMAND whose response queue
 *       is non-empty (usbrndis_vendor_request 0x4638 -> usbrndis_inform_
 *       response_available 0x587c) and once more by every REMOTE_NDIS_
 *       INDICATE_STATUS_MSG enqueue (usbrndis_indicate_status_msg 0x599c;
 *       the io-pkt-side producers of that call are outside this model,
 *       the modeled entry point is usb_ep0_rndis_link_status);
 *     - the interrupt URB carries a buffer of the endpoint's
 *       wMaxPacketSize (usbrndis_init_mem 0x68c0 allocates dev+0x7f0 of
 *       the size usbrndis_parse_descriptors_acm stored there and writes
 *       0x01 into its first byte 0x68d4);
 *     - MAIN121, the wire length is now EXTRACTED end to end: the
 *       driver submits the notification URB with LENGTH 1
 *       (usbd_setup_interrupt 4th argument, 0x58d4 - the same argument
 *       position that carries the 0x4000 RX length in usbd_setup_bulk,
 *       0x7588) over the dev+0x7f0 buffer, and the ChipIdea DCD
 *       (devu-usbrndis-msm8960-ci.so sha b3811ff5) programs that length
 *       into the DTD total_bytes (chip_idea_transfer 0x34fc stores it,
 *       0x354c shifts it into the DTD), so the wire packet on 0x81 is
 *       exactly ONE byte {0x01}.  The open RNDIS spec describes an
 *       8-byte notification structure; MAIN120 emitted it, MAIN121
 *       corrects the model to the factory bytes (bytes win);
 *     - one notification per event; reading it consumes it (a completed
 *       URB is not re-sent; usbrndis_int_cbf 0x4c48 is a no-op).
 */
#define RNDIS_PACKET_MSG 0x00000001u
#define RNDIS_PACKET_HEADER 44u
#define RNDIS_PACKET_DATA_OFFSET 36u
#define RNDIS_RX_URB_SIZE 0x4000u         /* EXTRACTED dev+0x7a0 */
#define RNDIS_MAX_FRAME 1514u             /* EXTRACTED dev+0x8f4 (1500) + 14 */

int usb_ep0_rndis_data_rx(const UsbEp0 *e, const uint8_t *bus, uint32_t len,
                          UsbRndisFrameCb cb, void *cb_arg,
                          char *why, size_t whylen)
{
    uint32_t rem = len;
    int frames = 0;

    if (!e->rndis.armed) {
        snprintf(why, whylen, "rndis data plane is not armed on this "
                 "descriptor table");
        return -1;
    }
    if (!e->rndis.initialized) {
        /* the factory arms its receive URBs (and thereby this callback)
         * only from usbrndis_initialize_msg -> usbrndis_initialize_receive */
        snprintf(why, whylen, "rndis receive runs only after REMOTE_NDIS_"
                 "INITIALIZE_MSG (usbrndis_initialize_receive)");
        return -1;
    }
    if (e->rndis.halted) {
        /* REMOTE_NDIS_HALT_MSG: usbrndis_device_halt 0x4134 aborts the
         * data pipes (0x4194), so no receive runs until the host sends a
         * fresh INITIALIZE (which clears the halt flag 0x5be8) */
        snprintf(why, whylen, "rndis receive is stopped: REMOTE_NDIS_HALT_"
                 "MSG aborted the data pipes (usbrndis_device_halt)");
        return -1;
    }
    while (rem > RNDIS_PACKET_HEADER && rem < RNDIS_RX_URB_SIZE) {
        uint32_t mlen = le32(bus + 4), doff = le32(bus + 8), dlen = le32(bus + 12);
        uint32_t mend = mlen < rem ? mlen : rem;

        if (le32(bus) != RNDIS_PACKET_MSG || doff < RNDIS_PACKET_DATA_OFFSET ||
            doff > mend || doff + 8 > mend ||
            dlen > RNDIS_MAX_FRAME || dlen > mend - (doff + 8)) {
            /* EXTRACTED factory gate: slogf "invalid RNDIS packet message",
             * the walk stops and the rest of the transfer is dropped */
            snprintf(why, whylen, "invalid RNDIS packet message (type 0x%08x "
                     "MessageLength %u DataOffset %u DataLength %u, %u bytes "
                     "left)", le32(bus), mlen, doff, dlen, rem);
            return -1;
        }
        cb(cb_arg, bus + doff + 8, (uint16_t)dlen);
        frames++;
        /* The factory payload gate above uses min(MessageLength, received),
         * so a complete frame may already have been delivered even when
         * the declared message extends past this transfer. Preserve that
         * delivery, but refuse the malformed chain before subtracting or
         * forming a pointer outside the caller's received buffer. */
        if (mlen > rem) {
            snprintf(why, whylen, "invalid RNDIS packet message "
                     "(MessageLength %u exceeds %u received bytes)", mlen, rem);
            return -1;
        }
        rem -= mlen;
        bus += mlen;
    }
    return frames;
}

bool usb_ep0_rndis_data_tx(const UsbEp0 *e, const uint8_t *frame,
                           uint16_t flen, uint8_t *out, uint16_t outmax,
                           uint16_t *outlen, char *why, size_t whylen)
{
    uint32_t total = RNDIS_PACKET_HEADER + flen;

    *outlen = 0;
    if (!e->rndis.armed) {
        snprintf(why, whylen, "rndis data plane is not armed on this "
                 "descriptor table");
        return false;
    }
    if (!e->rndis.initialized) {
        /* the io-pkt stack cannot hand packets up before INITIALIZE put
         * the interface up (usbrndis_initialize_msg -> advertise) */
        snprintf(why, whylen, "rndis transmit runs only after REMOTE_NDIS_"
                 "INITIALIZE_MSG");
        return false;
    }
    if (e->rndis.halted) {
        /* REMOTE_NDIS_HALT_MSG: usbrndis_device_halt 0x4134 flushes the
         * TX queue and aborts the pipes; a send would hit the aborted
         * pipe until a fresh INITIALIZE clears the halt flag */
        snprintf(why, whylen, "rndis transmit is stopped: REMOTE_NDIS_HALT_"
                 "MSG flushed the TX queue and aborted the pipes "
                 "(usbrndis_device_halt)");
        return false;
    }
    if (!e->rndis.data_in_maxpkt) {
        snprintf(why, whylen, "armed descriptor table lists no IN bulk data "
                 "endpoint (the full-speed factory table: bytes win)");
        return false;
    }
    if (total > e->rndis.host_max_xfer) {
        /* EXTRACTED send-loop cap (dev+0x8b8): the packet is not sent */
        snprintf(why, whylen, "bus message %u bytes exceeds the negotiated "
                 "MaxTransferSize cap %u", total, e->rndis.host_max_xfer);
        return false;
    }
    if (total + (total % e->rndis.data_in_maxpkt ? 0 : 1) > outmax ||
        RNDIS_PACKET_HEADER + flen > outmax) {
        snprintf(why, whylen, "bus message %u bytes larger than the caller "
                 "buffer %u", total, outmax);
        return false;
    }
    memset(out, 0, RNDIS_PACKET_HEADER);
    put_le32(out, RNDIS_PACKET_MSG);
    put_le32(out + 4, total);
    put_le32(out + 8, RNDIS_PACKET_DATA_OFFSET);
    put_le32(out + 12, flen);
    memcpy(out + RNDIS_PACKET_HEADER, frame, flen);
    *outlen = (uint16_t)total;
    if (total % e->rndis.data_in_maxpkt == 0) {
        out[total] = 0;                /* EXTRACTED pad byte 0x5fac..0x5fcc */
        *outlen = (uint16_t)(total + 1);
    }
    return true;
}

bool usb_ep0_rndis_notify_pending(const UsbEp0 *e)
{
    return e->rndis.armed && e->rndis.notify_pending;
}

bool usb_ep0_rndis_notification_get(UsbEp0 *e, uint8_t out[8],
                                    uint16_t *len, char *why, size_t whylen)
{
    static const uint8_t notification[1] = {
        0x01,                          /* RESPONSE_AVAILABLE, wire byte 1 */
    };

    *len = 0;
    if (!e->rndis.armed) {
        snprintf(why, whylen, "rndis notification endpoint is not armed on "
                 "this descriptor table");
        return false;
    }
    if (!e->rndis.notify_pending) {
        /* no event: the endpoint stays idle (NAK), nothing is sent */
        return false;
    }
    memcpy(out, notification, sizeof(notification));
    *len = (uint16_t)sizeof(notification);
    e->rndis.notify_pending--;
    return true;
}

int usb_ep0_standard(UsbEp0 *e, const Mhi2qUsbSetup *s, uint8_t *buf,
                     uint16_t *actual, char *why, size_t n)
{
    const uint8_t *cfg = e->d->config;
    uint8_t rcpt = s->bmRequestType & 0x1f;
    bool in = s->bmRequestType & 0x80;

    *actual = 0;
    if (s->bmRequestType & 0x60) {
        if (e->rndis.armed) {
            if (s->bmRequestType == 0x21 && s->bRequest == 0x00) {
                return rndis_command(e, s, buf, why, n);
            }
            if (s->bmRequestType == 0xa1 && s->bRequest == 0x01) {
                return rndis_get_response(e, s, buf, actual, why, n);
            }
        }
        return EP0_NOT_STANDARD;
    }
    /* USB2 9.4.1/2/5/7/10 leave these requests unspecified in Default.
     * Address state is distinct from unconfigured Default: device features
     * can be valid there. TEST_MODE has its own mandatory Default exception,
     * but its physical signaling is still outside this model. */
    if (!e->addr && !e->config &&
        (s->bRequest == 0 || s->bRequest == 1 || s->bRequest == 3 ||
         s->bRequest == 8 || s->bRequest == 9 || s->bRequest == 10 ||
         s->bRequest == 11)) {
        return refuse(why, n, "request in Default state has no modeled behavior", s);
    }
    switch (s->bRequest) {
    case 0: /* GET_STATUS */
        if (!in || s->wValue || s->wLength != 2) {
            break;
        }
        if (rcpt == 0 && !s->wIndex) {
            /* USB2 9.6.3 distinguishes advertised power capability from the
             * current source reported by 9.4.5. No runtime source is captured
             * for a self-power-capable module; do not manufacture D0=1. */
            if (cfg[7] & 0x40) {
                return refuse(why, n, "current self-power source is unknown; descriptor is capability only", s);
            }
            buf[0] = e->remote_wakeup << 1;
        } else if (rcpt == 1) {
            if (!e->config || s->wIndex >= e->n_if) {
                return EP0_STALL;
            }
            buf[0] = 0;
        } else if (rcpt == 2) {
            if (!ep_valid(e, s->wIndex) || (!e->config && (s->wIndex & 0x7f))) {
                return EP0_STALL;
            }
            int type = endpoint_type(e, (uint8_t)s->wIndex);
            /* This profile has no optional EP0/control/ISO HALT feature. */
            buf[0] = (type == 2 || type == 3) ?
                     (e->halted >> halt_bit((uint8_t)s->wIndex) & 1) : 0;
        } else {
            break;
        }
        buf[1] = 0;
        *actual = 2;
        return EP0_ACK;
    case 1: /* CLEAR_FEATURE */
    case 3: /* SET_FEATURE */
        if (in || s->wLength) {
            break;
        }
        if (rcpt == 0 && s->wValue == 1 && !s->wIndex) {
            if (!(cfg[7] & 0x20)) {
                return EP0_STALL;           /* not remote-wakeup capable */
            }
            e->remote_wakeup = s->bRequest == 3;
            return EP0_ACK;
        }
        if (rcpt == 0 && s->wValue == 2) {
            if (s->bRequest == 1) {
                return EP0_STALL; /* 9.4.1: TEST_MODE cannot be cleared. */
            }
            return refuse(why, n, "TEST_MODE on this device not evidenced", s);
        }
        if (rcpt == 2 && s->wValue == 0) {
            if (!ep_valid(e, s->wIndex)) {
                return EP0_STALL;
            }
            int type = endpoint_type(e, (uint8_t)s->wIndex);
            if (type != 2 && type != 3) {
                return EP0_STALL; /* ISO never halts; optional control HALT absent. */
            }
            if (s->bRequest == 3) {
                e->halted |= 1u << halt_bit((uint8_t)s->wIndex);
            } else {
                e->halted &= ~(1u << halt_bit((uint8_t)s->wIndex));
            }
            return EP0_ACK;
        }
        return EP0_STALL;                   /* no other standard features */
    case 5: /* SET_ADDRESS */
        if (in || rcpt || s->wIndex || s->wLength || s->wValue > 127) {
            break;
        }
        if (e->config) {
            return refuse(why, n, "SET_ADDRESS in Configured state is unspecified", s);
        }
        e->addr = (uint8_t)s->wValue;
        return EP0_ACK;
    case 6: /* GET_DESCRIPTOR */
        if (!in || rcpt) {
            break;
        }
        return get_descriptor(e, s, buf, actual, why, n);
    case 8: /* GET_CONFIGURATION */
        if (!in || rcpt || s->wValue || s->wIndex || s->wLength != 1) {
            break;
        }
        buf[0] = e->config;
        *actual = 1;
        return EP0_ACK;
    case 9: /* SET_CONFIGURATION */
        if (in || rcpt || s->wIndex || s->wLength || s->wValue > 0xff) {
            break;
        }
        if (s->wValue && s->wValue != cfg[5]) {
            return EP0_STALL;
        }
        /* 9.1.1.5 resets endpoint state; 9.4.5 only specifies reset/CLEAR
         * for device remote wakeup. Do not invent a reconfiguration clear. */
        e->config = (uint8_t)s->wValue;
        memset(e->alt, 0, sizeof(e->alt));
        e->halted = 0;
        return EP0_ACK;
    case 10: /* GET_INTERFACE */
        if (!in || rcpt != 1 || s->wValue || s->wLength != 1) {
            break;
        }
        if (!e->config || s->wIndex >= e->n_if) {
            return EP0_STALL;
        }
        buf[0] = e->alt[s->wIndex];
        *actual = 1;
        return EP0_ACK;
    case 11: /* SET_INTERFACE */
        if (in || rcpt != 1 || s->wLength) {
            break;
        }
        if (!e->config || s->wIndex >= e->n_if ||
            !interface_alternative(e, s->wIndex, s->wValue)) {
            return EP0_STALL;
        }
        e->alt[s->wIndex] = (uint8_t)s->wValue;
        e->halted &= ~interface_endpoints(e, s->wIndex);
        return EP0_ACK;
    case 12: /* SYNCH_FRAME needs an actual endpoint frame clock. */
        if (in && rcpt == 2 && !s->wValue && s->wLength == 2 &&
            ep_valid(e, s->wIndex) && endpoint_type(e, (uint8_t)s->wIndex) == 1) {
            return refuse(why, n, "isochronous frame synchronization source not modeled", s);
        }
        return EP0_STALL;
    }
    return refuse(why, n, "standard request form not evidenced for this device", s);
}

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = v & 0xff;
    p[1] = v >> 8;
}

static void device_desc(uint8_t *p, uint16_t bcdusb, uint8_t cls, uint8_t sub,
                        uint8_t proto, uint16_t pid, uint16_t bcddev,
                        uint8_t iprod, uint8_t iser)
{
    p[0] = 18;
    p[1] = DT_DEVICE;
    put_le16(p + 2, bcdusb);
    p[4] = cls;
    p[5] = sub;
    p[6] = proto;
    p[7] = 64;                      /* bMaxPacketSize0, EXTRACTED */
    put_le16(p + 8, 0x0424);
    put_le16(p + 10, pid);
    put_le16(p + 12, bcddev);
    p[14] = 0;                      /* iManufacturer: none printed, INFERRED */
    p[15] = iprod;
    p[16] = iser;
    p[17] = 1;                      /* bNumConfigurations, EXTRACTED */
}

bool usb_desc_hfc2530(UsbEp0Desc *d, uint8_t iproduct, uint8_t iserial,
                      const char *serial, char *why, size_t whylen)
{
    static const uint8_t cfg[] = {
        9, DT_CONFIG, 18, 0, 1, 1, 0, 0xc0, 0,     /* value 1, self-powered, 0 mA */
        9, DT_INTERFACE, 0, 0, 0, 0xff, 0xff, 0xff, 0, /* FF/FF/FF, EP0 only (INFERRED) */
    };

    memset(d, 0, sizeof(*d));
    if (!iproduct || !iserial || iproduct == iserial ||
        iproduct >= EP0_MAX_STR || iserial >= EP0_MAX_STR) {
        snprintf(why, whylen, "hfc2530: iProduct/iSerial indices must be distinct "
                 "1..%d (not in the capture: explicit input)", EP0_MAX_STR - 1);
        return false;
    }
    d->name = "hfc2530";
    /* class 00; SubClass/Protocol 0 per USB 2.0 9.6.1 (not printed: RECONSTRUCTED) */
    device_desc(d->device, 0x0200, 0, 0, 0, 0x2530, 0x0116, iproduct, iserial);
    memcpy(d->config, cfg, sizeof(cfg));
    d->config_len = sizeof(cfg);
    d->langid = 0x0409;
    d->str[iproduct] = "Ve10Ot1Au21Di55P1u1abP2u2abAxOc";   /* EXTRACTED iProduct */
    if (serial) {
        d->str[iserial] = serial;                           /* private input */
    } else {
        d->str_private_missing = (uint8_t)(1u << iserial);
    }
    return true;
}

bool usb_desc_als6a(UsbEp0Desc *d, uint8_t imanufacturer, uint8_t iproduct,
                    char *why, size_t whylen)
{
    /*
     * interface: class/subclass/protocol EXTRACTED; interrupt IN:
     * - If0=false: CAPTURED mmx-boot-log.stdout:2118-2120 + EXTRACTED
     *   devnp-ecmplus.so (ecm_parse_descriptor failed leaves If0 to devc-serusb)
     * - If2=true: EXTRACTED devc-serusb wm_parse_interface_endpoints (0x60)
     * - If4/If5=true: EXTRACTED devnp-ecmplus + CAPTURED ecm0/ecm1 attach
     */
    static const struct { uint8_t sub, proto; bool intr; } ifs[6] = {
        { 0xff, 0xff, false }, { 0x42, 0x01, false }, { 0x00, 0x00, true },
        { 0x00, 0x00, false }, { 0xff, 0xff, true }, { 0xff, 0xff, true },
    };
    uint8_t *c = d->config, *p = c + 9, in = 1, outn = 1;

    memset(d, 0, sizeof(*d));
    if (!imanufacturer || !iproduct || imanufacturer == iproduct ||
        imanufacturer >= EP0_MAX_STR || iproduct >= EP0_MAX_STR) {
        snprintf(why, whylen, "als6a: iManufacturer/iProduct indices must be "
                 "distinct 1..%d (not in the capture: explicit input)",
                 EP0_MAX_STR - 1);
        return false;
    }
    d->name = "als6a";
    d->device[0] = 18;
    d->device[1] = DT_DEVICE;
    put_le16(d->device + 2, 0x0200);         /* EXTRACTED v2.00 */
    d->device[7] = 64;                       /* EXTRACTED */
    put_le16(d->device + 8, 0x1e2d);         /* EXTRACTED Cinterion */
    put_le16(d->device + 10, 0x0060);
    put_le16(d->device + 12, 0x0232);        /* EXTRACTED r2.32 */
    d->device[14] = imanufacturer;
    d->device[15] = iproduct;
    d->device[16] = 0;                       /* EXTRACTED: no serial string */
    d->device[17] = 1;
    for (int i = 0; i < 6; i++) {
        uint8_t neps = ifs[i].intr ? 3 : 2;
        const uint8_t ifd[] = { 9, DT_INTERFACE, (uint8_t)i, 0, neps, 0xff,
                                ifs[i].sub, ifs[i].proto, 0 };

        memcpy(p, ifd, 9);
        p += 9;
        /* ASSUMED: addresses in interface order, HS bulk wMaxPacketSize 512
         * (USB 2.0 5.8.3: the only HS bulk value), interrupt 16 bytes /
         * bInterval 9 (32 ms) */
        const uint8_t bo[] = { 7, DT_ENDPOINT, outn++, 2, 0x00, 0x02, 0 };
        const uint8_t bi[] = { 7, DT_ENDPOINT, (uint8_t)(0x80 | in++), 2, 0x00, 0x02, 0 };
        memcpy(p, bo, 7);
        memcpy(p + 7, bi, 7);
        p += 14;
        if (ifs[i].intr) {
            const uint8_t ii[] = { 7, DT_ENDPOINT, (uint8_t)(0x80 | in++), 3, 16, 0, 9 };
            memcpy(p, ii, 7);
            p += 7;
        }
    }
    d->config_len = (uint16_t)(p - c);
    const uint8_t head[] = { 9, DT_CONFIG, (uint8_t)d->config_len,
                             (uint8_t)(d->config_len >> 8), 6, 1, 0,
                             0x80, 250 };     /* EXTRACTED bus-powered, 500 mA */
    memcpy(c, head, 9);
    d->langid = 0x0409;                      /* EXTRACTED */
    d->str[imanufacturer] = "Cinterion";     /* EXTRACTED */
    d->str[iproduct] = "LTE Modem";          /* EXTRACTED */
    return true;
}

bool usb_desc_hub4502(UsbEp0Desc *d, uint8_t ep_addr, uint8_t interval,
                      char *why, size_t whylen)
{
    uint8_t *c = d->config;

    memset(d, 0, sizeof(*d));
    if ((ep_addr & 0x80) == 0 || (ep_addr & 0x70) || !(ep_addr & 0x0f) ||
        interval < 1 || interval > 16) {
        snprintf(why, whylen, "hub4502: status endpoint address/bInterval invalid "
                 "(not in the capture: explicit input, IN 1..15, bInterval 1..16)");
        return false;
    }
    d->name = "hub4502";
    device_desc(d->device, 0x0201, 9, 0, 2, 0x4502, 0x0202, 0, 0);
    /* one config, value 1, self-powered + remote wakeup, MaxPower 2 mA (EXTRACTED);
     * alt0 single-TT proto 1, alt1 multi-TT proto 2 (EXTRACTED); one interrupt IN
     * status endpoint per alt, wMaxPacketSize 1 = (3 ports + 1) bits rounded up
     * (USB 2.0 11.12.3, RECONSTRUCTED) */
    static const uint8_t head[] = { 9, DT_CONFIG, 41, 0, 1, 1, 0, 0xe0, 1 };
    memcpy(c, head, sizeof(head));
    for (int alt = 0; alt < 2; alt++) {
        uint8_t *p = c + 9 + alt * 16;
        const uint8_t ifd[] = { 9, DT_INTERFACE, 0, (uint8_t)alt, 1, 9, 0,
                                (uint8_t)(alt + 1), 0 };
        const uint8_t epd[] = { 7, DT_ENDPOINT, ep_addr, 3, 1, 0, interval };
        memcpy(p, ifd, sizeof(ifd));
        memcpy(p + 9, epd, sizeof(epd));
    }
    d->config_len = 41;
    d->langid = 0;                  /* EXTRACTED: "No string descriptors" */
    return true;
}

/* 05C6:F00E "USB RNDIS Device": descriptor table of the RNDIS function the
 * HU itself presents on the OTG device port (io-usb-dcd usbrndis-msm8960-ci
 * + devn-usbrndis-device.so of the io-pkt-v4-hc network stack, consumers per
 * evidence/work-packages/W12/descriptors.json).  Every byte below is
 * EXTRACTED from the factory MU1316 table
 * Firmwares/HU/MHI2Q_US_AUG22_P5087_MU1316/extracted/system/etc/
 * raw_desc_usb_rndis.lua (USBDC_VENDOR_ID 0x05C6, USBDC_PRODUCT_ID 0xF00E,
 * USBDC_REVISION 0x0100, one configuration): device descriptor, the
 * high-speed and full-speed configurations it defines, and its string
 * table (LANGID 0x0409).  Requests outside this table are refused by the
 * EP0 core.  Arming this table (usb_ep0_init) enables the RNDIS control
 * plane (MAIN118): the SEND_ENCAPSULATED_COMMAND / GET_ENCAPSULATED_
 * RESPONSE class requests are answered with the semantics recorded from
 * the factory devn-usbrndis-device.so binary (see the RNDIS section above);
 * all other class/vendor requests keep returning EP0_NOT_STANDARD.
 * Recorded factory quirk kept verbatim: the full-speed configuration's
 * endpoint lua comments are swapped relative to the bytes - the descriptor
 * commented "Data Out" carries bEndpointAddress 0x82 (= IN bulk #2, 64 B)
 * and the one commented "Data In" carries 0x03 (= OUT #3, direction bit
 * clear).  Bytes win (comments are not behaviour): the factory
 * usbrndis_parse_descriptors_data (0x69ec) opens its bulk IN pipe on
 * exactly the &0x80 endpoint, so the full-speed function uses IN 0x82 /
 * OUT 0x03.  MAIN118's earlier "no IN data endpoint" reading of this
 * table is corrected here (descriptor bytes unchanged). */
bool usb_desc_rndis_qc(UsbEp0Desc *d, bool hs, char *why, size_t whylen)
{
    /* the table cannot be partial: every byte is fixed by the factory file */
    (void)why;
    (void)whylen;
    static const uint8_t cfg_hs[] = {
        9, DT_CONFIG, 0x3e, 0, 2, 1, 0, 0xc0, 0,       /* 2 ifaces, value 1 */
        9, DT_INTERFACE, 0, 0, 1, 0x02, 0x02, 0xff, 0, /* Comm class if0 */
        5, 0x24, 0x00, 0x01, 0x10,                     /* Header bcdCDC 1.10 */
        5, 0x24, 0x01, 0x00, 0x00,                     /* Call mgmt, ENOSUP */
        4, 0x24, 0x02, 0x00,                           /* ACM, bmCaps 0 */
        7, DT_ENDPOINT, 0x81, 3, 8, 0, 8,              /* Notification IN1 int */
        9, DT_INTERFACE, 1, 0, 2, 0x0a, 0, 0, 7,       /* Data class if1 */
        7, DT_ENDPOINT, 0x02, 2, 0x00, 0x02, 0,        /* OUT2 bulk 512 */
        7, DT_ENDPOINT, 0x83, 2, 0x00, 0x02, 0,        /* IN3 bulk 512 */
    };
    static const uint8_t cfg_fs[] = {
        9, DT_CONFIG, 0x3e, 0, 2, 1, 0, 0xc0, 0,
        9, DT_INTERFACE, 0, 0, 1, 0x02, 0x02, 0xff, 0,
        5, 0x24, 0x00, 0x01, 0x10,
        5, 0x24, 0x01, 0x00, 0x00,
        4, 0x24, 0x02, 0x00,
        7, DT_ENDPOINT, 0x81, 3, 8, 0, 1,              /* bInterval 1 at FS */
        9, DT_INTERFACE, 1, 0, 2, 0x0a, 0, 0, 0,       /* iInterface 0 at FS */
        7, DT_ENDPOINT, 0x82, 2, 0x40, 0, 0,           /* OUT2 bulk 64 */
        7, DT_ENDPOINT, 0x03, 2, 0x40, 0, 0,           /* factory bytes, see above */
    };

    memset(d, 0, sizeof(*d));
    d->name = "rndis-qc";
    /* device descriptor: bcdUSB 2.00, class 02/00/00, MPS 64, 05C6:F00E,
     * bcdDevice 0x0100, iManufacturer/iProduct/iSerial 1/2/3, 1 config */
    static const uint8_t dev[18] = {
        18, DT_DEVICE, 0x00, 0x02, 0x02, 0, 0, 0x40,
        0xe6, 0x05, 0x0e, 0xf0, 0x00, 0x01, 1, 2, 3, 1,
    };
    memcpy(d->device, dev, sizeof(dev));
    memcpy(d->config, hs ? cfg_hs : cfg_fs, sizeof(cfg_hs));
    d->config_len = sizeof(cfg_hs);
    d->langid = 0x0409;             /* EXTRACTED string index 0 */
    d->str[1] = "USB RNDIS Device";               /* EXTRACTED iManufacturer */
    d->str[2] = "RNDIS Communications Device";    /* EXTRACTED iProduct */
    d->str[3] = "19/07/2000";                     /* EXTRACTED iSerialNumber */
    return true;
}
