/* SPDX-License-Identifier: GPL-2.0-or-later
 * W12 standalone EP0 standard-request core (no QEMU headers) and the
 * evidence descriptor tables of the MU1316 MediaConnector module.
 *
 * Descriptor values: evidence/work-packages/W12/live-usb-topology.json
 * (extracted.devices, usb -vv sha ccc5a75b...).  Everything the capture does
 * not show is either an explicit caller input or refused (EP0_REFUSED with a
 * reason the QOM wrapper prints together with qTD PA and CPU PC).
 */
#ifndef MHI2Q_W12_USB_EP0_H
#define MHI2Q_W12_USB_EP0_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include "mhi2q_usb_transport.h"

#define EP0_MAX_STR 8
#define EP0_MAX_IF 8
#define EP0_MAX_EP 8
#define EP0_CFG_MAX 256

enum {
    EP0_ACK = 0,          /* handled */
    EP0_STALL = -1,       /* request error the USB 2.0 spec/evidence defines */
    EP0_REFUSED = -2,     /* behaviour not evidenced: caller logs `why`, STALL */
    EP0_NOT_STANDARD = 1, /* class/vendor request: caller dispatches */
};

/* RNDIS control plane (05C6:F00E, devn-usbrndis-device.so), armed when the
 * descriptor set is usb_desc_rndis_qc().  Sources:
 *  - EXTRACTED: the factory driver binary (dynsym + decompile, MAIN118 pins
 *    in evidence/work-packages/W12/main118-w12.json) - completion field
 *    values, supported-OID table rndis_supported_oids (29 OIDs, 116 bytes),
 *    status codes RNDIS_STATUS_SUCCESS/NOT_SUPPORTED/INVALID_DATA, the SET
 *    gates and the packet-filter store;
 *  - EXTRACTED: app/armle/scripts/usbdc_init.sh line 27 "rndis_mac=0002
 *    00000002" + the driver QNX_usage text ("Interface address of the
 *    controller reported to host") = the OID_802_3_PERMANENT/CURRENT_ADDRESS
 *    answer;
 *  - REFERENCE: RNDIS specification rev 1.0 (open document) - message
 *    layouts, offsets relative to RequestId, the REMOTE_NDIS_PACKET_MSG
 *    layout (DataOffset relative to the start of the DataOffset field,
 *    multipacket messages, host adheres to the device PacketAlignmentFactor).
 *    The RESPONSE_AVAILABLE wire form is EXTRACTED (MAIN121): the factory
 *    arms a one-byte interrupt URB (usbd_setup_interrupt len 1, byte 0x01)
 *    and the ChipIdea DCD programs that length into the DTD, so the wire
 *    packet on 0x81 is exactly one byte, not the spec 8-byte structure.
 *
 * MAIN121 control plane: the factory dispatcher (usbrndis_control_write_
 * request 0x5c18) handles HALT 3, RESET 6, host type-7 and KEEPALIVE 8:
 *   - HALT answers no RNDIS completion (usbrndis_control_status status
 *     stage only) and usbrndis_device_halt 0x4134 sets the halt flag
 *     dev+0x14 |= 0x2000, flushes the TX queue and aborts the data pipes
 *     (the response queue and the negotiated cap persist; a fresh
 *     INITIALIZE clears the halt flag 0x5be8);
 *   - RESET (usbrndis_reset_msg 0x5208) first clears the response queue
 *     (usbrndis_clear_response_queue 0x4c4c) and then enqueues the
 *     16-byte RESET_CMPLT {0x80000006, 16, Status 0, AddressingReset 0}
 *     - the RequestId is not echoed, the completion has no such field;
 *   - KEEPALIVE (usbrndis_keepalive_msg 0x5178) enqueues the 16-byte
 *     KEEPALIVE_CMPLT {0x80000008, 16, RequestId echo, Status 0};
 *   - a host-sent type 7 is reinterpreted by the dispatcher (0x5d94) as
 *     usbrndis_link_status_change(dev, !halted): the current link state
 *     is enqueued as a REMOTE_NDIS_INDICATE_STATUS_MSG;
 *   - link status (usbrndis_link_status_change 0x59bc): UP answers
 *     RNDIS_STATUS_MEDIA_CONNECT 0x4001000B, DOWN answers RNDIS_STATUS_
 *     MEDIA_DISCONNECT 0x4001000C, both enqueued by usbrndis_indicate_
 *     status_msg 0x5920 as the 20-byte message {7, 20, status, 0, 0}
 *     followed by its own RESPONSE_AVAILABLE raise (0x59a4).  INITIALIZE
 *     itself emits MEDIA_CONNECT this way (usbrndis_initialize_msg
 *     0x5bf8), so the queue after INITIALIZE holds [INITIALIZE_CMPLT,
 *     INDICATE(MEDIA_CONNECT)] and two RESPONSE_AVAILABLE events.
 *   - RESPONSE_AVAILABLE is raised once per processed SEND when the queue
 *     is non-empty (usbrndis_vendor_request 0x4638), so HALT raises one
 *     only if undrained responses remain.
 * The response FIFO mirrors the factory doubly-linked list (head
 * dev+0x8cc, tail dev+0x8d0, count dev+0x7f8, usbrndis_enqueue_response
 * 0x50f0); the factory has no capacity constant (memory-bound usbd_alloc
 * per entry), the model replaces unbounded growth with a documented
 * RNDIS_QUEUE_DEPTH and a visible refusal.
 * For INITIALIZE and host type 7, capacity is checked before any state or
 * notification mutation: INITIALIZE reserves two slots; type 7 reserves one.
 * This model-bound policy prevents a partially committed host command.
 * The separate link-status caller API retains the extracted enqueue-failure
 * behavior (false plus its unconditional notification raise).
 *
 * Data plane (MAIN120, same sources): usb_ep0_rndis_data_rx /
 * usb_ep0_rndis_data_tx below carry the REMOTE_NDIS_PACKET_MSG semantics
 * recorded from usbrndis_rcv_cbf (0x47a4) and usbrndis_send (0x5e3c) of
 * the same binary; the RESPONSE_AVAILABLE notification of the 0x81
 * interrupt endpoint is usb_ep0_rndis_notification_get. */

/* Model bound for the response FIFO (see the MAIN121 comment above): the
 * factory queue is memory-bound with no constant; 8 exceeds every factory
 * flow (INITIALIZE queues at most 2) and an overflow refuses visibly. */
#define RNDIS_QUEUE_DEPTH 8
/* Largest queued completion: QUERY_CMPLT 24 + the 116-byte OID list */
#define RNDIS_MSG_MAX 140

typedef struct UsbEp0Rndis {
    bool armed;                    /* descriptor set is usb_desc_rndis_qc() */
    bool initialized;              /* INITIALIZE accepted, HALT/none since */
    bool halted;                   /* EXTRACTED dev+0x14 flag 0x2000: set by
                                    * REMOTE_NDIS_HALT_MSG, cleared by the
                                    * next INITIALIZE; the data pipes are
                                    * aborted while set */
    uint32_t packet_filter;        /* SET OID_GEN_CURRENT_PACKET_FILTER value */
    uint32_t host_max_xfer;        /* EXTRACTED dev+0x8b8: INITIALIZE
                                    * MaxTransferSize capped at 0x4000 */
    uint16_t data_in_maxpkt;       /* EXTRACTED dev+0x840: wMaxPacketSize of
                                    * the data interface bulk IN endpoint of
                                    * the armed table (0: table has none) */
    uint8_t mac[6];                /* EXTRACTED rndis_mac */
    uint8_t queue[RNDIS_QUEUE_DEPTH][RNDIS_MSG_MAX];
    uint16_t queue_len[RNDIS_QUEUE_DEPTH];
    uint8_t queue_head, queue_count;   /* FIFO: head index, occupied count */
    uint32_t notify_pending;       /* RESPONSE_AVAILABLE events raised minus
                                    * notifications read from EP 0x81 */
} UsbEp0Rndis;

typedef struct UsbEp0Desc {
    const char *name;
    uint8_t device[18];
    uint8_t config[EP0_CFG_MAX];
    uint16_t config_len;
    uint16_t langid;                 /* 0: device has no string descriptors */
    const char *str[EP0_MAX_STR];    /* index -> ASCII value, NULL = none */
    uint8_t str_private_missing;     /* bit i: index i exists, value not given */
} UsbEp0Desc;

typedef struct UsbEp0 {
    const UsbEp0Desc *d;
    uint8_t addr, config;
    uint8_t alt[EP0_MAX_IF];
    uint8_t n_if, max_alt[EP0_MAX_IF];
    bool remote_wakeup;
    uint32_t halted;                 /* bit (ep & 0xf) + 16 * IN */
    UsbEp0Rndis rndis;               /* armed by usb_ep0_init for rndis-qc */
} UsbEp0;

/* Chapter9 logical request state only. The packet adapter has no device
 * DATA0/1 sequence latch: clearing HALT/reconfiguring resets logical features,
 * not proof of wire-toggle/packet duplicate behavior. GET_STATUS(DEVICE)
 * refuses self-power-capable configurations lacking a current power source;
 * descriptor capability does not initialize runtime power status. */
/* Returns false (and `why`) if the descriptor set is malformed. */
bool usb_ep0_init(UsbEp0 *e, const UsbEp0Desc *d, char *why, size_t whylen);
void usb_ep0_reset(UsbEp0 *e);        /* USB bus reset: Default state */
int usb_ep0_standard(UsbEp0 *e, const Mhi2qUsbSetup *s, uint8_t *buf,
                     uint16_t *actual, char *why, size_t whylen);
/* Is endpoint `addr` (0x81 ...) part of the active configuration/alt? */
bool usb_ep0_ep_active(const UsbEp0 *e, uint8_t addr);

/* REMOTE_NDIS_PACKET_MSG de-encapsulation: the factory usbrndis_rcv_cbf
 * walk over one received bulk transfer.  `frame_cb` runs for every frame
 * delivered (the factory chains them and hands the chain to io-pkt after
 * the walk).  Returns the number of frames delivered, or -1 with `why`
 * when the factory "invalid RNDIS packet message" gate fired (the walk
 * stops and the rest of the transfer is dropped; frames already handed to
 * frame_cb stay delivered, exactly as in the factory callback). An oversized
 * MessageLength with a complete payload preserves that delivery but refuses
 * the malformed chain before advancing outside the received allocation. */
typedef void (*UsbRndisFrameCb)(void *arg, const uint8_t *frame,
                                uint16_t len);
int usb_ep0_rndis_data_rx(const UsbEp0 *e, const uint8_t *bus, uint32_t len,
                          UsbRndisFrameCb cb, void *cb_arg,
                          char *why, size_t whylen);
/* REMOTE_NDIS_PACKET_MSG encapsulation of one frame exactly as the factory
 * usbrndis_send builds its bus message (EXTRACTED): header 44 B, MessageType
 * 1, DataOffset 36, DataLength `flen`, MessageLength = 44 + flen (the
 * alignment mask dev+0x792 stays 0 in the factory configuration - no pad),
 * one packet per bus message (dev+0x79c default 1, option rndis_max_pkts is
 * not in the factory mount line), one 0x00 pad byte appended when the total
 * is an exact multiple of the bulk IN max packet (dev+0x840, so the final
 * bus packet is short instead of an automatic ZLP), total refused beyond
 * the negotiated MaxTransferSize cap (dev+0x8b8). */
bool usb_ep0_rndis_data_tx(const UsbEp0 *e, const uint8_t *frame,
                           uint16_t flen, uint8_t *out, uint16_t outmax,
                           uint16_t *outlen, char *why, size_t whylen);
/* RESPONSE_AVAILABLE notification cycle of the 0x81 interrupt endpoint.
 * An event is raised for every processed SEND_ENCAPSULATED_COMMAND whose
 * response queue is non-empty (EXTRACTED usbrndis_vendor_request 0x4638)
 * and once more by every REMOTE_NDIS_INDICATE_STATUS_MSG enqueue
 * (usbrndis_indicate_status_msg 0x59a4 raises it itself).
 * usb_ep0_rndis_notification_get delivers one notification per event and
 * consumes it.  The wire form is EXTRACTED (MAIN121): the factory driver
 * arms a one-entry interrupt URB over its dev+0x7f0 buffer whose first
 * byte is 0x01 (usbrndis_init_mem 0x68c0/0x68d4) with URB length 1
 * (usbd_setup_interrupt 4th argument 0x58d4, same argument position as
 * the 0x4000 RX length of usbd_setup_bulk 0x7588), and the ChipIdea DCD
 * programs that length into the DTD total_bytes (chip_idea_transfer
 * 0x34fc/0x354c), so the wire packet is exactly ONE byte {0x01} - not the
 * 8-byte structure the open RNDIS spec describes.  MAIN120 emitted the
 * spec structure; MAIN121 corrects the model to the factory bytes (bytes
 * win).  With no event pending the endpoint stays idle (returns false -
 * nothing to send; the caller observes NAK). */
bool usb_ep0_rndis_notify_pending(const UsbEp0 *e);
bool usb_ep0_rndis_notification_get(UsbEp0 *e, uint8_t out[8],
                                    uint16_t *len, char *why, size_t whylen);
/* Device-initiated link status indication: the modeled entry point of the
 * EXTRACTED usbrndis_link_status_change (0x59bc) - enqueues the 20-byte
 * REMOTE_NDIS_INDICATE_STATUS_MSG {7, 20, RNDIS_STATUS_MEDIA_CONNECT
 * 0x4001000B (up) / RNDIS_STATUS_MEDIA_DISCONNECT 0x4001000C (down), 0, 0}
 * (usbrndis_indicate_status_msg 0x5920) and raises RESPONSE_AVAILABLE
 * (0x59a4 raises it itself).  The io-pkt-side producers of the call are
 * outside this model; the caller supplies the media state.  Returns false
 * (with `why`) when the FIFO is full - the visible refusal. */
bool usb_ep0_rndis_link_status(UsbEp0 *e, bool up, char *why, size_t whylen);
/* Number of completions currently queued for GET_ENCAPSULATED_RESPONSE
 * (the EXTRACTED dev+0x7f8 counter of usbrndis_enqueue_response). */
unsigned usb_ep0_rndis_response_depth(const UsbEp0 *e);

/* 0424:2530 Hub Feature Controller (hc0 address 2).  iProduct/iSerial
 * indices are not in the capture: callers pass them (1..7, distinct).
 * serial NULL = private input not provided (string request refused). */
bool usb_desc_hfc2530(UsbEp0Desc *d, uint8_t iproduct, uint8_t iserial,
                      const char *serial, char *why, size_t whylen);
/* 05C6:F00E "USB RNDIS Device": the RNDIS function the HU itself presents
 * on the OTG device port (io-usb-dcd + devn-usbrndis-device.so of the
 * io-pkt-v4-hc stack).  `hs` selects the high-speed or full-speed
 * configuration the factory file writes for that bus speed.  Every byte
 * is EXTRACTED from the factory descriptor table; requests beyond it are
 * refused.  Arming this table also arms the RNDIS control plane in
 * usb_ep0_standard: SEND_ENCAPSULATED_COMMAND (0x21/0x00) and
 * GET_ENCAPSULATED_RESPONSE (0xa1/0x01) are answered with the control-plane
 * responses recorded from devn-usbrndis-device.so (UsbEp0Rndis above);
 * every other class/vendor request still returns EP0_NOT_STANDARD. */
bool usb_desc_rndis_qc(UsbEp0Desc *d, bool hs, char *why, size_t whylen);
/* 1e2d:0060 Cinterion ALS6A "LTE Modem" (hc1 address 1, USB3 root port).
 * EXTRACTED (live usb -vv): bcdUSB 2.00, bcdDevice 2.32, class 00, EP0 64,
 * iManufacturer "Cinterion", iProduct "LTE Modem", no serial, LANGID 0409,
 * one configuration (bus-powered 0x80, 500 mA), six interfaces 0/0..5/0:
 * FF/FF/FF, FF/42/01, FF/00/00, FF/00/00, FF/FF/FF, FF/FF/FF.
 * String indices are not in the capture: callers pass them (1..7, distinct).
 * Endpoint descriptors are not in the capture: ASSUMED from the factory
 * parsers (docs/work-notes/W12/als6a-device-model.md) - every interface
 * bulk OUT + bulk IN (devc-serusb wm_parse_interface_endpoints), interfaces
 * 0/2/4/5 also interrupt IN (serusb interface 2 for did 0x60; devnp-ecmplus
 * single-interface vendor mode on the FF/FF interfaces). */
bool usb_desc_als6a(UsbEp0Desc *d, uint8_t imanufacturer, uint8_t iproduct,
                    char *why, size_t whylen);
/* 0424:4502 hub (hc0 address 1).  The status-change endpoint address and
 * bInterval are not in the capture: callers pass them. */
bool usb_desc_hub4502(UsbEp0Desc *d, uint8_t ep_addr, uint8_t interval,
                      char *why, size_t whylen);

#endif
