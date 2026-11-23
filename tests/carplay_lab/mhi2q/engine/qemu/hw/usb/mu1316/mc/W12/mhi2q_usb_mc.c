/* SPDX-License-Identifier: GPL-2.0-or-later
 * MHI2Q W12: USB devices of the MediaConnector 2.5 module (vehicle side,
 * presence CURRENT): hub 0424:4502 and its Hub Feature Controller function
 * 0424:2530 on internal port 3.  Descriptors only from the live capture
 * (usb_ep0.c); class/vendor EP0 requests of the function go to a backend
 * bound through mhi2q_usb_transport.h (W33).  Port plumbing follows the QEMU
 * USB core contract (hw/usb/dev-hub.c pattern, MIT, Fabrice Bellard).
 *
 * Every request without evidence is logged as MHI2Q_USB_REFUSED with the qTD
 * physical address and the vCPU PC, answered with STALL and stops the
 * machine (shutdown code 2), the same policy as unmodelled MMIO.
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "hw/qdev-properties.h"
#include "hw/usb.h"
#include "migration/vmstate.h"
#include "sysemu/cpus.h"
#include "sysemu/runstate.h"
#include "hub4502_core.h"

#define UNSET32 UINT32_MAX

OBJECT_DECLARE_SIMPLE_TYPE(Mhi2qUsbFn, MHI2Q_USB_FN)
OBJECT_DECLARE_SIMPLE_TYPE(Mhi2qUsbHub, MHI2Q_USB_HUB4502)

struct Mhi2qUsbFn {
    USBDevice parent_obj;
    char *function;
    uint32_t iproduct, iserial;      /* iSerial value: USBDevice "serial" (private) */
    uint32_t imanufacturer;          /* als6a only */
    UsbEp0Desc desc;
    UsbEp0 ep0;
    Mhi2qUsbFnBackend be;
    bool bound;
};

struct Mhi2qUsbHub {
    USBDevice parent_obj;
    uint32_t ep_addr, interval, removable;
    uint64_t port_reset_ns;
    Hub4502 core;
    USBPort ports[HUB4502_PORTS];
    USBEndpoint *intr;
    QEMUTimer *timer;
};

static void usb_refused(USBDevice *dev, USBPacket *p, const Mhi2qUsbSetup *s,
                        const char *why)
{
    g_autofree char *path = object_get_canonical_path(OBJECT(dev));

    if (s) {
        error_report("MHI2Q_USB_REFUSED dev=%s addr=%u rt=0x%02x req=0x%02x "
                     "wValue=0x%04x wIndex=0x%04x wLength=%u qtd=0x%08" PRIx64
                     " pc=0x%08" PRIx64 ": %s", path, dev->addr, s->bmRequestType,
                     s->bRequest, s->wValue, s->wIndex, s->wLength, p->id,
                     mhi2q_usb_current_pc(), why);
    } else {
        error_report("MHI2Q_USB_REFUSED dev=%s addr=%u ep=0x%02x pid=0x%02x "
                     "qtd=0x%08" PRIx64 " pc=0x%08" PRIx64 ": %s", path, dev->addr,
                     p->ep ? p->ep->nr : 0, p->pid, p->id, mhi2q_usb_current_pc(), why);
    }
    p->status = USB_RET_STALL;
    qemu_system_shutdown_request_with_code(SHUTDOWN_CAUSE_GUEST_PANIC, 2);
    if (current_cpu) {
        cpu_stop_current();
    }
}

static Mhi2qUsbSetup to_setup(int request, int value, int index, int length)
{
    return (Mhi2qUsbSetup) {
        .bmRequestType = request >> 8, .bRequest = request & 0xff,
        .wValue = value, .wIndex = index, .wLength = length,
    };
}

/* Standard part shared by both devices; returns true when finished. */
static bool ep0_standard(USBDevice *dev, UsbEp0 *e, USBPacket *p,
                         const Mhi2qUsbSetup *s, uint8_t *data)
{
    char why[200];
    uint16_t actual = 0;
    int r = usb_ep0_standard(e, s, data, &actual, why, sizeof(why));

    switch (r) {
    case EP0_ACK:
        dev->addr = e->addr;
        dev->remote_wakeup = e->remote_wakeup;
        /* USBEndpoint/USBPacket carry no device DATA0/1 sequence state.
         * Host qTD toggles belong to EHCI and must not be rewritten here.
         * Chapter9 endpoint resets are logical state, not verified PID timing. */
        p->actual_length = actual;
        return true;
    case EP0_STALL:
        p->status = USB_RET_STALL;
        return true;
    case EP0_REFUSED:
        usb_refused(dev, p, s, why);
        return true;
    }
    return false;
}

/* ------------------------------------------------------------ HFC function */

bool mhi2q_usb_fn_bind(DeviceState *fn, const Mhi2qUsbFnBackend *be, Error **errp)
{
    Mhi2qUsbFn *f = (Mhi2qUsbFn *)object_dynamic_cast(OBJECT(fn), TYPE_MHI2Q_USB_FN);

    if (!f) {
        error_setg(errp, "mhi2q_usb_fn_bind: not a %s", TYPE_MHI2Q_USB_FN);
        return false;
    }
    if (!be || be->version != MHI2Q_USB_TRANSPORT_VERSION || !be->control) {
        error_setg(errp, "mhi2q_usb_fn_bind: backend version %u (W12 provides %u) "
                   "or control hook missing", be ? be->version : 0,
                   MHI2Q_USB_TRANSPORT_VERSION);
        return false;
    }
    if (f->bound) {
        error_setg(errp, "mhi2q_usb_fn_bind: %s already has a backend",
                   f->desc.name);
        return false;
    }
    f->be = *be;
    f->bound = true;
    if (f->be.event) {
        f->be.event(f->be.opaque, MHI2Q_USB_EV_POWER_ON);
    }
    return true;
}

static void fn_realize(USBDevice *dev, Error **errp)
{
    Mhi2qUsbFn *f = MHI2Q_USB_FN(dev);
    char why[200];

    if (f->function && !strcmp(f->function, "als6a")) {
        /* Fitted ALS6A LTE module (W30 / docs/work-notes/W12/als6a-device-model.md):
         * enumeration from the capture, endpoints ASSUMED, no AT firmware. */
        if (f->imanufacturer == UNSET32 || f->iproduct == UNSET32 ||
            f->imanufacturer > 0xff || f->iproduct > 0xff ||
            !usb_desc_als6a(&f->desc, f->imanufacturer, f->iproduct,
                            why, sizeof(why)) ||
            !usb_ep0_init(&f->ep0, &f->desc, why, sizeof(why))) {
            if (f->imanufacturer == UNSET32 || f->iproduct == UNSET32) {
                snprintf(why, sizeof(why), "imanufacturer-index/iproduct-index "
                         "are not in the capture: explicit input required");
            }
            error_setg(errp, "%s: %s", TYPE_MHI2Q_USB_FN, why);
            return;
        }
        dev->speedmask = USB_SPEED_MASK_HIGH;     /* EXTRACTED: High speed */
        return;
    }
    if (!f->function || strcmp(f->function, "hfc2530")) {
        error_setg(errp, "%s: function=hfc2530|als6a are the evidenced functions",
                   TYPE_MHI2Q_USB_FN);
        return;
    }
    if (f->iproduct == UNSET32 || f->iserial == UNSET32 ||
        f->iproduct > 0xff || f->iserial > 0xff ||
        !usb_desc_hfc2530(&f->desc, f->iproduct, f->iserial, dev->serial,
                          why, sizeof(why)) ||
        !usb_ep0_init(&f->ep0, &f->desc, why, sizeof(why))) {
        if (f->iproduct == UNSET32 || f->iserial == UNSET32) {
            snprintf(why, sizeof(why), "iproduct-index/iserial-index are not in "
                     "the capture: explicit input required");
        }
        error_setg(errp, "%s: %s", TYPE_MHI2Q_USB_FN, why);
        return;
    }
    dev->speedmask = USB_SPEED_MASK_HIGH;     /* EXTRACTED: High speed */
}

static void fn_unrealize(USBDevice *dev)
{
    Mhi2qUsbFn *f = MHI2Q_USB_FN(dev);

    if (f->bound && f->be.event) {
        f->be.event(f->be.opaque, MHI2Q_USB_EV_POWER_OFF);
    }
}

static void fn_handle_reset(USBDevice *dev)
{
    Mhi2qUsbFn *f = MHI2Q_USB_FN(dev);

    usb_ep0_reset(&f->ep0);
    if (f->bound && f->be.event) {
        f->be.event(f->be.opaque, MHI2Q_USB_EV_PORT_RESET);
    }
}

static void fn_handle_control(USBDevice *dev, USBPacket *p, int request,
                              int value, int index, int length, uint8_t *data)
{
    Mhi2qUsbFn *f = MHI2Q_USB_FN(dev);
    Mhi2qUsbSetup s = to_setup(request, value, index, length);
    uint16_t actual = 0;
    int r;

    if (ep0_standard(dev, &f->ep0, p, &s, data)) {
        return;
    }
    if (!f->bound) {
        usb_refused(dev, p, &s, !strcmp(f->desc.name, "als6a") ?
                    "ALS6A class/vendor request: module firmware behaviour not "
                    "modelled (no AT transcripts)" :
                    "no backend bound to the HFC function");
        return;
    }
    r = f->be.control(f->be.opaque, &s, data, &actual);
    if (r == MHI2Q_USB_ACK && actual <= s.wLength) {
        p->actual_length = (s.bmRequestType & 0x80) ? actual : 0;
    } else if (r == MHI2Q_USB_STALL) {
        p->status = USB_RET_STALL;
    } else {
        usb_refused(dev, p, &s, r == MHI2Q_USB_REFUSED ? "backend refused "
                    "(see its report above)" : "backend returned an invalid code");
    }
}

static void fn_handle_data(USBDevice *dev, USBPacket *p)
{
    Mhi2qUsbFn *f = MHI2Q_USB_FN(dev);
    QEMUIOVector *iov = p->combined ? &p->combined->iov : &p->iov;
    g_autofree uint8_t *buf = NULL;
    size_t len, actual = 0;
    bool is_in;
    uint8_t ep;
    int r;

    if (!f->bound || !f->be.data) {
        usb_refused(dev, p, NULL, !strcmp(f->desc.name, "als6a") ?
                    "ALS6A data interface I/O: module firmware behaviour not "
                    "modelled (no AT transcripts; endpoints ASSUMED)" :
                    "HFC has EP0 only (INFERRED); data endpoint access");
        return;
    }
    if (p->pid != USB_TOKEN_IN && p->pid != USB_TOKEN_OUT) {
        usb_refused(dev, p, NULL, "unexpected USB data packet PID");
        return;
    }
    if (!p->ep || !p->ep->nr) {
        usb_refused(dev, p, NULL, "data packet without non-zero endpoint");
        return;
    }
    is_in = (p->pid == USB_TOKEN_IN);
    ep = (is_in ? 0x80u : 0u) | p->ep->nr;
    if (!usb_ep0_ep_active(&f->ep0, ep)) {
        usb_refused(dev, p, NULL, "data endpoint not active/not configured");
        return;
    }
    if ((f->ep0.halted >> ((ep & 0xf) + (is_in ? 16 : 0))) & 1) {
        p->status = USB_RET_STALL;
        return;
    }
    len = iov->size;
    if (len > 65536u) {
        usb_refused(dev, p, NULL, "USB data transfer exceeds 64 KiB cap");
        return;
    }
    if (len > 0u) {
        buf = g_malloc0(len);
        if (!is_in) {
            iov_to_buf(iov->iov, iov->niov, 0, buf, len);
        }
    }
    r = f->be.data(f->be.opaque, ep, is_in, buf, len, &actual);
    if (r == MHI2Q_USB_ACK && actual <= len) {
        if (is_in) {
            if (actual > 0u) {
                usb_packet_copy(p, buf, actual);
            } else {
                p->actual_length = 0;
            }
        } else {
            p->actual_length = (int)actual;
        }
    } else if (r == MHI2Q_USB_NAK) {
        p->status = USB_RET_NAK;
    } else if (r == MHI2Q_USB_STALL) {
        p->status = USB_RET_STALL;
    } else {
        usb_refused(dev, p, NULL, r == MHI2Q_USB_REFUSED ? "backend refused "
                    "(see its report above)" : "backend returned an invalid code");
    }
}

static const VMStateDescription fn_vmstate = {
    .name = TYPE_MHI2Q_USB_FN,
    .unmigratable = 1,               /* backend state is outside W12 */
};

static Property fn_props[] = {
    DEFINE_PROP_STRING("function", Mhi2qUsbFn, function),
    DEFINE_PROP_UINT32("iproduct-index", Mhi2qUsbFn, iproduct, UNSET32),
    DEFINE_PROP_UINT32("iserial-index", Mhi2qUsbFn, iserial, UNSET32),
    DEFINE_PROP_UINT32("imanufacturer-index", Mhi2qUsbFn, imanufacturer, UNSET32),
    DEFINE_PROP_END_OF_LIST(),
};

static void fn_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);

    uc->realize = fn_realize;
    uc->unrealize = fn_unrealize;
    uc->product_desc = "MHI2Q MediaConnector HFC 0424:2530";
    uc->handle_reset = fn_handle_reset;
    uc->handle_control = fn_handle_control;
    uc->handle_data = fn_handle_data;
    dc->vmsd = &fn_vmstate;
    dc->desc = "MediaConnector Hub Feature Controller function (W12, evidence descriptors)";
    device_class_set_props(dc, fn_props);
}

/* --------------------------------------------------------------------- hub */

static void hub_rearm(Mhi2qUsbHub *h)
{
    int64_t t = hub4502_next_deadline(&h->core);

    if (t < 0) {
        timer_del(h->timer);
    } else {
        timer_mod(h->timer, t);
    }
}

static void hub_notify(Mhi2qUsbHub *h)
{
    if (hub4502_status_bitmap(&h->core)) {
        usb_wakeup(h->intr, 0);
    }
    hub_rearm(h);
}

static void hub_timer(void *opaque)
{
    Mhi2qUsbHub *h = opaque;

    hub4502_advance(&h->core, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    hub_notify(h);
}

static void hub_reset_device(void *opaque, int port)
{
    Mhi2qUsbHub *h = opaque;
    USBDevice *d = h->ports[port - 1].dev;

    if (d && d->attached) {
        usb_device_reset(d);
    }
}

static void hub_port_attach(USBPort *port)
{
    Mhi2qUsbHub *h = port->opaque;

    hub4502_set_device(&h->core, port->index + 1, true,
                       port->dev->speed == USB_SPEED_HIGH,
                       qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    hub_notify(h);
}

static void hub_port_detach(USBPort *port)
{
    Mhi2qUsbHub *h = port->opaque;
    USBDevice *dev = USB_DEVICE(h);

    dev->port->ops->child_detach(dev->port, port->dev);
    hub4502_set_device(&h->core, port->index + 1, false, false,
                       qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    hub_notify(h);
}

static void hub_port_child_detach(USBPort *port, USBDevice *child)
{
    USBDevice *dev = USB_DEVICE(port->opaque);

    dev->port->ops->child_detach(dev->port, child);
}

static void hub_port_wakeup(USBPort *port)
{
    /* downstream remote wakeup: not evidenced on this module, ignored */
}

static void hub_port_complete(USBPort *port, USBPacket *packet)
{
    USBDevice *dev = USB_DEVICE(port->opaque);

    dev->port->ops->complete(dev->port, packet);
}

static USBPortOps hub_port_ops = {
    .attach = hub_port_attach,
    .detach = hub_port_detach,
    .child_detach = hub_port_child_detach,
    .wakeup = hub_port_wakeup,
    .complete = hub_port_complete,
};

static USBDevice *hub_find_device(USBDevice *dev, uint8_t addr)
{
    Mhi2qUsbHub *h = MHI2Q_USB_HUB4502(dev);

    for (int i = 0; i < HUB4502_PORTS; i++) {
        if (hub4502_port_routable(&h->core, i + 1)) {
            USBDevice *d = usb_find_device(&h->ports[i], addr);
            if (d) {
                return d;
            }
        }
    }
    return NULL;
}

static void hub_realize(USBDevice *dev, Error **errp)
{
    Mhi2qUsbHub *h = MHI2Q_USB_HUB4502(dev);
    char why[200];

    if (h->ep_addr == UNSET32 || h->interval == UNSET32) {
        error_setg(errp, "%s: status-ep-address/status-ep-interval are not in "
                   "the capture: explicit input required", TYPE_MHI2Q_USB_HUB4502);
        return;
    }
    if (h->ep_addr > 0xff || h->interval > 0xff || h->removable > 0xff ||
        !hub4502_init(&h->core, h->ep_addr, h->interval, h->removable,
                      h->port_reset_ns, why, sizeof(why))) {
        error_setg(errp, "%s: %s", TYPE_MHI2Q_USB_HUB4502,
                   h->ep_addr > 0xff ? "property out of range" : why);
        return;
    }
    if (dev->port->hubcount >= 5) {
        error_setg(errp, "usb hub chain too deep");
        return;
    }
    h->core.opaque = h;
    h->core.reset_device = hub_reset_device;
    dev->speedmask = USB_SPEED_MASK_HIGH;     /* EXTRACTED: High speed */
    h->intr = usb_ep_get(dev, USB_TOKEN_IN, h->ep_addr & 0xf);
    usb_ep_set_type(dev, USB_TOKEN_IN, h->ep_addr & 0xf, USB_ENDPOINT_XFER_INT);
    usb_ep_set_max_packet_size(dev, USB_TOKEN_IN, h->ep_addr & 0xf, 1);
    h->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, hub_timer, h);
    for (int i = 0; i < HUB4502_PORTS; i++) {
        /* HS only: FS/LS devices need the transaction translator, which the
         * EHCI model lacks (split transactions): QEMU refuses such an attach */
        usb_register_port(usb_bus_from_device(dev), &h->ports[i], h, i,
                          &hub_port_ops, USB_SPEED_MASK_HIGH);
        usb_port_location(&h->ports[i], dev->port, i + 1);
    }
}

static void hub_unrealize(USBDevice *dev)
{
    Mhi2qUsbHub *h = MHI2Q_USB_HUB4502(dev);

    for (int i = 0; i < HUB4502_PORTS; i++) {
        usb_unregister_port(usb_bus_from_device(dev), &h->ports[i]);
    }
    timer_free(h->timer);
}

static void hub_handle_reset(USBDevice *dev)
{
    Mhi2qUsbHub *h = MHI2Q_USB_HUB4502(dev);

    hub4502_reset(&h->core);
    hub_rearm(h);
}

static void hub_handle_control(USBDevice *dev, USBPacket *p, int request,
                               int value, int index, int length, uint8_t *data)
{
    Mhi2qUsbHub *h = MHI2Q_USB_HUB4502(dev);
    Mhi2qUsbSetup s = to_setup(request, value, index, length);
    char why[200];
    uint16_t actual = 0;
    int r;

    if (ep0_standard(dev, &h->core.ep0, p, &s, data)) {
        return;
    }
    if ((s.bmRequestType & 0x60) != 0x20) {
        usb_refused(dev, p, &s, "hub vendor request not evidenced");
        return;
    }
    r = hub4502_class(&h->core, &s, data, &actual,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), why, sizeof(why));
    if (r == EP0_ACK) {
        p->actual_length = actual;
    } else if (r == EP0_STALL) {
        p->status = USB_RET_STALL;
    } else {
        usb_refused(dev, p, &s, why);
    }
    hub_notify(h);
}

static void hub_handle_data(USBDevice *dev, USBPacket *p)
{
    Mhi2qUsbHub *h = MHI2Q_USB_HUB4502(dev);
    uint8_t ep = (p->pid == USB_TOKEN_IN ? 0x80 : 0) | p->ep->nr;
    uint8_t bitmap;

    if (ep != h->ep_addr || !usb_ep0_ep_active(&h->core.ep0, ep)) {
        usb_refused(dev, p, NULL, "hub data endpoint not active/not evidenced");
        return;
    }
    if (h->core.ep0.halted >> (16 + (ep & 0xf)) & 1) {
        p->status = USB_RET_STALL;
        return;
    }
    hub4502_advance(&h->core, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    bitmap = hub4502_status_bitmap(&h->core);
    if (!bitmap) {
        p->status = USB_RET_NAK;
    } else if (p->iov.size < 1) {
        p->status = USB_RET_BABBLE;
    } else {
        usb_packet_copy(p, &bitmap, 1);
    }
    hub_rearm(h);
}

static const VMStateDescription hub_vmstate = {
    .name = TYPE_MHI2Q_USB_HUB4502,
    .unmigratable = 1,
};

static Property hub_props[] = {
    DEFINE_PROP_UINT32("status-ep-address", Mhi2qUsbHub, ep_addr, UNSET32),
    DEFINE_PROP_UINT32("status-ep-interval", Mhi2qUsbHub, interval, UNSET32),
    /* INFERRED: port 3 (internal HFC) non-removable, user sockets 1/2 removable */
    DEFINE_PROP_UINT32("device-removable", Mhi2qUsbHub, removable, 0x08),
    DEFINE_PROP_UINT64("port-reset-ns", Mhi2qUsbHub, port_reset_ns, 0),
    DEFINE_PROP_END_OF_LIST(),
};

static void hub_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);

    uc->realize = hub_realize;
    uc->unrealize = hub_unrealize;
    uc->product_desc = "MHI2Q MediaConnector hub 0424:4502";
    uc->find_device = hub_find_device;
    uc->handle_reset = hub_handle_reset;
    uc->handle_control = hub_handle_control;
    uc->handle_data = hub_handle_data;
    dc->vmsd = &hub_vmstate;
    dc->desc = "MediaConnector hub 0424:4502 (W12, evidence descriptors, no TT)";
    set_bit(DEVICE_CATEGORY_BRIDGE, dc->categories);
    device_class_set_props(dc, hub_props);
}

static const TypeInfo mc_types[] = {
    {
        .name = TYPE_MHI2Q_USB_FN,
        .parent = TYPE_USB_DEVICE,
        .instance_size = sizeof(Mhi2qUsbFn),
        .class_init = fn_class_init,
    }, {
        .name = TYPE_MHI2Q_USB_HUB4502,
        .parent = TYPE_USB_DEVICE,
        .instance_size = sizeof(Mhi2qUsbHub),
        .class_init = hub_class_init,
    },
};

DEFINE_TYPES(mc_types)
