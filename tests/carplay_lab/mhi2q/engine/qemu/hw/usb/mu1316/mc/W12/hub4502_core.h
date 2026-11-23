/* SPDX-License-Identifier: GPL-2.0-or-later
 * W12 standalone core of the MediaConnector hub 0424:4502 (no QEMU headers):
 * USB 2.0 hub class requests and the downstream port state machine.
 *
 * Hub descriptor values are EXTRACTED (usb -vv): 3 ports, wHubCharacteristics
 * 0x000d (individual power switching, compound device, individual OC),
 * bPwrOn2PwrGood 50 (100 ms), bHubContrCurrent 1 mA.  Behaviour follows
 * USB 2.0 chapter 11 (RECONSTRUCTED).  Not modelled and refused visibly:
 * transaction translator requests (no split transactions in the EHCI model),
 * port test mode, power switching of the internal HFC port 3.
 * Timing: power-good = descriptor value; resume 20 ms (USB 2.0 TDRSMDN);
 * port reset duration is not evidenced and must be given (port_reset_ns).
 */
#ifndef MHI2Q_W12_HUB4502_CORE_H
#define MHI2Q_W12_HUB4502_CORE_H

#include "usb_ep0.h"

#define HUB4502_PORTS 3
#define HUB4502_HFC_PORT 3          /* internal Hub Feature Controller port */

#define HUBP_CONNECTION  0x0001
#define HUBP_ENABLE      0x0002
#define HUBP_SUSPEND     0x0004
#define HUBP_OVERCURRENT 0x0008
#define HUBP_RESET       0x0010
#define HUBP_POWER       0x0100
#define HUBP_LOWSPEED    0x0200
#define HUBP_HIGHSPEED   0x0400

#define HUBC_CONNECTION  0x0001
#define HUBC_ENABLE      0x0002
#define HUBC_SUSPEND     0x0004
#define HUBC_OVERCURRENT 0x0008
#define HUBC_RESET       0x0010

typedef struct Hub4502Port {
    uint16_t status, change;
    bool present, hs;               /* downstream device attached (wrapper) */
    int64_t power_good_at, reset_done_at, resume_done_at;  /* -1: none */
} Hub4502Port;

typedef struct Hub4502 {
    UsbEp0Desc desc;
    UsbEp0 ep0;
    uint8_t removable;              /* DeviceRemovable bitmap (INFERRED 0x08) */
    uint64_t port_reset_ns;         /* 0: not provided -> PORT_RESET refused */
    Hub4502Port port[HUB4502_PORTS];
    void *opaque;
    /* port reset finished on an attached device: wrapper resets the device */
    void (*reset_device)(void *opaque, int port);
} Hub4502;

bool hub4502_init(Hub4502 *h, uint8_t ep_addr, uint8_t interval, uint8_t removable,
                  uint64_t port_reset_ns, char *why, size_t whylen);
void hub4502_reset(Hub4502 *h);     /* hub USB reset / power-on */
/* Class request (bmRequestType type bits = class). */
int hub4502_class(Hub4502 *h, const Mhi2qUsbSetup *s, uint8_t *buf,
                  uint16_t *actual, int64_t now, char *why, size_t whylen);
/* Downstream attach/detach; returns true if a change bit was set. */
bool hub4502_set_device(Hub4502 *h, int port, bool present, bool hs, int64_t now);
/* Run timers up to now; returns true if a change bit was set. */
bool hub4502_advance(Hub4502 *h, int64_t now);
int64_t hub4502_next_deadline(const Hub4502 *h);   /* -1: none */
uint8_t hub4502_status_bitmap(const Hub4502 *h);    /* bit n: port n changed */
bool hub4502_port_routable(const Hub4502 *h, int port);  /* enabled, not suspended */

#endif
