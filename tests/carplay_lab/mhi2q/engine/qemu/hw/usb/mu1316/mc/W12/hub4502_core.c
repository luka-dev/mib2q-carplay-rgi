/* SPDX-License-Identifier: GPL-2.0-or-later
 * MediaConnector hub 0424:4502 class requests + port state machine.  See header.
 */
#include "hub4502_core.h"

#include <stdio.h>
#include <string.h>

#define PWRON2PWRGOOD_NS (50 * 2 * 1000000LL)   /* bPwrOn2PwrGood 50, EXTRACTED */
#define RESUME_NS (20 * 1000000LL)              /* USB 2.0 TDRSMDN, RECONSTRUCTED */

/* USB 2.0 Table 11-17 feature selectors */
enum {
    F_CONNECTION = 0, F_ENABLE = 1, F_SUSPEND = 2, F_OVER_CURRENT = 3,
    F_RESET = 4, F_POWER = 8, F_LOW_SPEED = 9, F_C_CONNECTION = 16,
    F_C_ENABLE = 17, F_C_SUSPEND = 18, F_C_OVER_CURRENT = 19, F_C_RESET = 20,
    F_TEST = 21, F_INDICATOR = 22,
};

static int refuse(char *why, size_t n, const char *msg, const Mhi2qUsbSetup *s)
{
    snprintf(why, n, "hub4502: %s (rt 0x%02x req 0x%02x wValue 0x%04x wIndex 0x%04x "
             "wLength %u)", msg, s->bmRequestType, s->bRequest, s->wValue,
             s->wIndex, s->wLength);
    return EP0_REFUSED;
}

static void port_off(Hub4502Port *p)
{
    p->status = 0;
    p->change = 0;
    p->power_good_at = p->reset_done_at = p->resume_done_at = -1;
}

bool hub4502_init(Hub4502 *h, uint8_t ep_addr, uint8_t interval, uint8_t removable,
                  uint64_t port_reset_ns, char *why, size_t whylen)
{
    memset(h, 0, sizeof(*h));
    if (removable & ~0x0e) {
        snprintf(why, whylen, "hub4502: DeviceRemovable %#x has bits outside ports 1..3",
                 removable);
        return false;
    }
    if (!usb_desc_hub4502(&h->desc, ep_addr, interval, why, whylen) ||
        !usb_ep0_init(&h->ep0, &h->desc, why, whylen)) {
        return false;
    }
    h->removable = removable;
    h->port_reset_ns = port_reset_ns;
    hub4502_reset(h);
    return true;
}

void hub4502_reset(Hub4502 *h)
{
    usb_ep0_reset(&h->ep0);
    /* individual power switching: ports Powered-off after hub reset (11.11) */
    for (int i = 0; i < HUB4502_PORTS; i++) {
        bool present = h->port[i].present, hs = h->port[i].hs;
        port_off(&h->port[i]);
        h->port[i].present = present;
        h->port[i].hs = hs;
    }
}

static void connect(Hub4502Port *p)
{
    p->status |= HUBP_CONNECTION;
    p->change |= HUBC_CONNECTION;
}

bool hub4502_set_device(Hub4502 *h, int port, bool present, bool hs, int64_t now)
{
    Hub4502Port *p = &h->port[port - 1];
    (void)now;
    p->present = present;
    p->hs = hs;
    if (!(p->status & HUBP_POWER) || p->power_good_at >= 0) {
        return false;               /* seen when power becomes good */
    }
    if (present) {
        connect(p);
    } else {
        /* disconnect disables the port without C_PORT_ENABLE (11.24.2.7.2.2) */
        p->status &= ~(HUBP_CONNECTION | HUBP_ENABLE | HUBP_SUSPEND | HUBP_RESET |
                       HUBP_HIGHSPEED);
        p->change |= HUBC_CONNECTION;
        p->reset_done_at = p->resume_done_at = -1;
    }
    return true;
}

bool hub4502_advance(Hub4502 *h, int64_t now)
{
    bool notify = false;
    for (int i = 0; i < HUB4502_PORTS; i++) {
        Hub4502Port *p = &h->port[i];
        if (p->power_good_at >= 0 && now >= p->power_good_at) {
            p->power_good_at = -1;
            if (p->present) {       /* INFERRED: attach seen at power-good */
                connect(p);
                notify = true;
            }
        }
        if (p->reset_done_at >= 0 && now >= p->reset_done_at) {
            p->reset_done_at = -1;
            p->status &= ~HUBP_RESET;
            p->change |= HUBC_RESET;
            notify = true;
            if (p->present && (p->status & HUBP_CONNECTION)) {
                /* HS chirp happens during reset: HS only reported afterwards */
                p->status |= HUBP_ENABLE | (p->hs ? HUBP_HIGHSPEED : 0);
                if (h->reset_device) {
                    h->reset_device(h->opaque, i + 1);
                }
            }
        }
        if (p->resume_done_at >= 0 && now >= p->resume_done_at) {
            p->resume_done_at = -1;
            p->status &= ~HUBP_SUSPEND;
            p->change |= HUBC_SUSPEND;
            notify = true;
        }
    }
    return notify;
}

int64_t hub4502_next_deadline(const Hub4502 *h)
{
    int64_t t = -1;
    for (int i = 0; i < HUB4502_PORTS; i++) {
        const int64_t c[3] = { h->port[i].power_good_at, h->port[i].reset_done_at,
                               h->port[i].resume_done_at };
        for (int k = 0; k < 3; k++) {
            if (c[k] >= 0 && (t < 0 || c[k] < t)) {
                t = c[k];
            }
        }
    }
    return t;
}

uint8_t hub4502_status_bitmap(const Hub4502 *h)
{
    uint8_t b = 0;
    for (int i = 0; i < HUB4502_PORTS; i++) {
        if (h->port[i].change) {
            b |= (uint8_t)(1u << (i + 1));
        }
    }
    return b;                       /* bit 0 hub change: never (no OC/power input) */
}

bool hub4502_port_routable(const Hub4502 *h, int port)
{
    uint16_t st = h->port[port - 1].status;
    return (st & (HUBP_ENABLE | HUBP_SUSPEND | HUBP_RESET)) == HUBP_ENABLE;
}

static int port_feature(Hub4502 *h, const Mhi2qUsbSetup *s, bool set, int64_t now,
                        char *why, size_t n)
{
    unsigned idx = s->wIndex & 0xff;
    Hub4502Port *p;

    if (idx < 1 || idx > HUB4502_PORTS || s->wLength ||
        (s->wValue != F_TEST && (s->wIndex >> 8))) {
        return EP0_STALL;
    }
    p = &h->port[idx - 1];
    switch (s->wValue) {
    case F_POWER:
        if (idx == HUB4502_HFC_PORT && !set) {
            return refuse(why, n, "power-off of the internal HFC port not evidenced", s);
        }
        if (set) {
            if (!(p->status & HUBP_POWER)) {
                p->status |= HUBP_POWER;
                p->power_good_at = now + PWRON2PWRGOOD_NS;
            }
        } else {
            port_off(p);            /* Powered-off: status and changes cleared */
        }
        return EP0_ACK;
    case F_RESET:
        if (!set) {
            return EP0_STALL;
        }
        if (!(p->status & HUBP_POWER)) {
            return EP0_STALL;       /* Powered-off: Request Error (11.24.2.13) */
        }
        if (!(p->status & HUBP_CONNECTION)) {
            return EP0_ACK;         /* Disconnected: no effect */
        }
        if (!h->port_reset_ns) {
            return refuse(why, n, "port reset duration not evidenced: pass "
                          "port-reset-ns", s);
        }
        p->status = (uint16_t)((p->status | HUBP_RESET) &
                               ~(HUBP_ENABLE | HUBP_SUSPEND | HUBP_HIGHSPEED));
        p->resume_done_at = -1;
        p->reset_done_at = now + (int64_t)h->port_reset_ns;
        return EP0_ACK;
    case F_SUSPEND:
        if (set) {
            if ((p->status & (HUBP_ENABLE | HUBP_RESET)) != HUBP_ENABLE) {
                return EP0_ACK;     /* only enabled ports suspend */
            }
            p->status |= HUBP_SUSPEND;
            p->resume_done_at = -1;
        } else if ((p->status & HUBP_SUSPEND) && p->resume_done_at < 0) {
            p->resume_done_at = now + RESUME_NS;
        }
        return EP0_ACK;
    case F_ENABLE:
        if (set) {
            return EP0_STALL;       /* ports are enabled only by reset */
        }
        p->status &= ~(HUBP_ENABLE | HUBP_SUSPEND | HUBP_HIGHSPEED);
        p->resume_done_at = -1;
        return EP0_ACK;
    case F_C_CONNECTION: case F_C_ENABLE: case F_C_SUSPEND:
    case F_C_OVER_CURRENT: case F_C_RESET:
        if (set) {
            return EP0_STALL;
        }
        p->change &= (uint16_t)~(1u << (s->wValue - F_C_CONNECTION));
        return EP0_ACK;
    case F_TEST:
        return refuse(why, n, "port test mode not modelled", s);
    case F_INDICATOR:
        return EP0_STALL;           /* wHubCharacteristics bit7 = 0: none */
    }
    return EP0_STALL;
}

int hub4502_class(Hub4502 *h, const Mhi2qUsbSetup *s, uint8_t *buf,
                  uint16_t *actual, int64_t now, char *why, size_t n)
{
    uint16_t req = (uint16_t)(s->bmRequestType << 8 | s->bRequest);

    *actual = 0;
    hub4502_advance(h, now);
    switch (req) {
    case 0xa000:                    /* GetHubStatus */
        if (s->wValue || s->wIndex || s->wLength != 4) {
            return EP0_STALL;
        }
        /* local power good, no over-current: ASSUME (no OC/power input modelled) */
        memset(buf, 0, 4);
        *actual = 4;
        return EP0_ACK;
    case 0xa300:                    /* GetPortStatus */
        if (s->wValue || s->wLength != 4 || s->wIndex < 1 || s->wIndex > HUB4502_PORTS) {
            return EP0_STALL;
        }
        buf[0] = h->port[s->wIndex - 1].status & 0xff;
        buf[1] = h->port[s->wIndex - 1].status >> 8;
        buf[2] = h->port[s->wIndex - 1].change & 0xff;
        buf[3] = h->port[s->wIndex - 1].change >> 8;
        *actual = 4;
        return EP0_ACK;
    case 0xa006: {                  /* GetHubDescriptor */
        const uint8_t hd[9] = { 9, 0x29, HUB4502_PORTS, 0x0d, 0x00, 50, 1,
                                h->removable, 0xff };
        if (s->wValue != 0x2900 || s->wIndex) {
            return EP0_STALL;
        }
        *actual = s->wLength < 9 ? s->wLength : 9;
        memcpy(buf, hd, *actual);
        return EP0_ACK;
    }
    case 0x2001:                    /* ClearHubFeature C_HUB_LOCAL_POWER/OC */
        return (s->wValue <= 1 && !s->wIndex && !s->wLength) ? EP0_ACK : EP0_STALL;
    case 0x2003:                    /* SetHubFeature: no settable hub features */
        return EP0_STALL;
    case 0x2301:
    case 0x2303:
        return port_feature(h, s, s->bRequest == 3, now, why, n);
    case 0x2308: case 0x2309: case 0xa30a: case 0x230b:
        return refuse(why, n, "transaction translator request: TT not modelled", s);
    case 0x2007:
        return refuse(why, n, "SetHubDescriptor not evidenced", s);
    }
    return refuse(why, n, "hub class request not evidenced", s);
}
