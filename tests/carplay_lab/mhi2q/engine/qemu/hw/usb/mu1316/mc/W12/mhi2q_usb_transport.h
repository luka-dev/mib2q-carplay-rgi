/* SPDX-License-Identifier: GPL-2.0-or-later
 * MHI2Q W12 USB transport API, version 1 (wave 6).
 *
 * How a function model (W33 0424:2530 bridge core, later W30 ALS6A) attaches
 * behind the native USB topology of MU1316:
 *
 *   mhi2q-hsusb (USB1 0x12500000, qdev id "mhi2q-usb1", bus "mhi2q-usb1.0")
 *     root port "1" -> mhi2q-usb-hub4502 (MediaConnector hub, 3 ports)
 *        port "1.3" -> mhi2q-usb-fn function=hfc2530 (Hub Feature Controller)
 *
 * W12 owns descriptors (evidence only, docs/work-notes/W12/contract-for-W33-w6.md)
 * and every standard EP0 request.  A backend bound with mhi2q_usb_fn_bind()
 * receives only class/vendor EP0 requests.  This header is plain C: the
 * Setup/return/backend part has no QEMU dependency, so standalone cores
 * (W33 smsc2530_i2c.c) and their sanitizer tests can include it.
 */
#ifndef MHI2Q_USB_TRANSPORT_H
#define MHI2Q_USB_TRANSPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MHI2Q_USB_TRANSPORT_VERSION 1u

#define TYPE_MHI2Q_HSUSB      "mhi2q-hsusb"
#define TYPE_MHI2Q_USB_HUB4502 "mhi2q-usb-hub4502"
#define TYPE_MHI2Q_USB_FN     "mhi2q-usb-fn"

/* Emulator-internal DMA requester tags for W14 DDR MPU origin resolution. */
#define MHI2Q_HSUSB1_DMA_REQUESTER_ID 0x1250u
#define MHI2Q_HSUSB3_DMA_REQUESTER_ID 0x1252u
#define MHI2Q_HSUSB4_DMA_REQUESTER_ID 0x1253u

static inline uint16_t mhi2q_hsusb_dma_requester_id(uint32_t base)
{
    switch (base) {
    case 0x12500000u: return MHI2Q_HSUSB1_DMA_REQUESTER_ID;
    case 0x12520000u: return MHI2Q_HSUSB3_DMA_REQUESTER_ID;
    case 0x12530000u: return MHI2Q_HSUSB4_DMA_REQUESTER_ID;
    default: return 0;
    }
}

/* Same layout as W33 S2530Setup. */
typedef struct Mhi2qUsbSetup {
    uint8_t bmRequestType, bRequest;
    uint16_t wValue, wIndex, wLength;
} Mhi2qUsbSetup;

enum {
    MHI2Q_USB_ACK = 0,      /* status stage ACK; IN: *actual <= wLength valid bytes */
    MHI2Q_USB_STALL = -1,   /* protocol STALL the device really gives (I2C NACK) */
    MHI2Q_USB_REFUSED = -2, /* not modelled: the backend already reported it with
                               its own name/PC; W12 adds qTD PA and STALLs */
    MHI2Q_USB_NAK = -3,     /* data IN/OUT pipe has no packet ready yet (re-poll) */
};

typedef enum Mhi2qUsbFnEvent {
    MHI2Q_USB_EV_PORT_RESET, /* USB reset of the function (hub/root port reset) */
    MHI2Q_USB_EV_POWER_OFF,  /* module power removed (unrealize, system reset) */
    MHI2Q_USB_EV_POWER_ON,   /* module power applied (realize, after system reset) */
} Mhi2qUsbFnEvent;

typedef struct Mhi2qUsbFnBackend {
    uint32_t version;   /* MHI2Q_USB_TRANSPORT_VERSION, checked by bind */
    void *opaque;
    /* EP0 request whose type bits (bmRequestType & 0x60) are class or vendor.
     * OUT: called after the DATA stage, buf holds wLength bytes.
     * IN: called at SETUP, buf has room for wLength bytes; set *actual.
     * Synchronous: runs in the EHCI schedule under the BQL, must not block. */
    int (*control)(void *opaque, const Mhi2qUsbSetup *s, uint8_t *buf,
                   uint16_t *actual);
    /* Optional. Bulk/Interrupt IN/OUT data endpoint dispatch for active
     * non-halted endpoints in the configured interface/alt. Synchronous in the
     * EHCI caller context (no main-loop BHs or host-time callbacks). */
    int (*data)(void *opaque, uint8_t ep_addr, bool is_in,
                uint8_t *buf, size_t len, size_t *actual);
    /* Optional.  What a USB reset does inside the function is the backend's
     * documented decision (UNKNOWN for the 2530 HFC). */
    void (*event)(void *opaque, Mhi2qUsbFnEvent ev);
} Mhi2qUsbFnBackend;

typedef struct DeviceState DeviceState;
typedef struct Error Error;

/* fn must be a TYPE_MHI2Q_USB_FN.  One backend per function; a second bind,
 * a NULL control hook or a version mismatch is an error. */
bool mhi2q_usb_fn_bind(DeviceState *fn, const Mhi2qUsbFnBackend *be, Error **errp);

/* PC of the vCPU while the EHCI schedule runs (0 if none).  This is NOT the
 * instruction that queued the qTD: W12 logs the qTD physical address too. */
uint64_t mhi2q_usb_current_pc(void);

#endif
