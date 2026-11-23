/* SPDX-License-Identifier: GPL-2.0-or-later
 * MHI2Q W33: QOM wrapper of the standalone 0424:2530 vendor EP0 core
 * (smsc2530_i2c.c) behind the W12 USB transport v1
 * (qemu/hw/mhi2q/W12/mhi2q_usb_transport.h).
 *
 * W12 owns the USB device: descriptors and standard EP0 requests of
 * mhi2q-usb-fn,function=hfc2530.  This device only receives its class/vendor
 * EP0 requests through mhi2q_usb_fn_bind():
 *   0x41/0x70 ENTER_PASSTHRU, 0x41/0x71 I2C write, 0xC1/0x72 I2C read,
 *   0x41/0x03 / 0xC1/0x04 XDATA GPIO write/read (EXTRACTED, mediaconnector);
 * everything else is refused by the core with a visible report.
 *
 * QEMU shapes:
 *   - link "usb-fn" (required): no link = no transport, realize fails, the
 *     function never gets a backend and enumeration of a bridge is impossible;
 *   - child I2CBus "i2c": the I2C side of the pass-through.  mfi=on (default,
 *     the chip is fitted: factory clients use /dev/i2c8:17) adds child
 *     "mfi-chip", an mhi2q-mfi-coproc I2C slave at 0x11 with its nRESET on
 *     hub-gpio[16]; its crypto stays off unless -global
 *     mhi2q-mfi-coproc.profile / auth-chardev opt in.  mfi=off: nothing ACKs;
 *   - W12 creates the module devices with -device (vehicle peripheral,
 *     CURRENT), so this is -device mhi2q-s2530-bridge,usb-fn=<hfc id>;
 *   - named GPIO out "hub-gpio"[24]: hub GPIO lines (line = bank * 8 + bit,
 *     bank 0..2 = XDATA 0x0831/0x0835/0x0839 + bank), level 0/1 or -1 when not
 *     driven.  Line 16 (0x0837 bit0) is the Apple-IC reset; lines 19 / 8 are
 *     the socket OTG switches (INFERRED from mediaconnector use).
 * Event decisions (W12 leaves them to W33, USB2530 behaviour UNKNOWN):
 *   PORT_RESET: STOP + leave pass-through, GPIO kept (ASSUME);
 *   POWER_OFF: STOP, lines undriven, requests refused; POWER_ON: hub POR,
 *   whose GPIO values are UNKNOWN (no hub configuration image locally), so
 *   XDATA reads before a guest write are refused.
 * Labelled GPIO inputs (all unset by default = the refusal above; 24-bit
 * values, bit n = line n, i.e. bits 7:0 = XDATA 0x0831/35/39, 15:8 =
 * 0x0832/36/3A, 23:16 = 0x0833/37/3B):
 *   por-dir + por-out (only together): hub power-on direction / output
 *     registers, applied at every hub power-on;
 *   gpio-in-mask + gpio-in: level of the lines the board drives or pulls
 *     while the hub does not drive them.  An input register byte is still
 *     refused while any undriven line of its bank is outside the mask.
 * The values are caller-supplied inputs (profile, with class and source);
 * the device has no built-in values and reports the ones it was given.
 * strict (default on): a refused request is reported and the machine stops,
 * like the other MHI2Q devices.  strict=off keeps running (diagnostic, the
 * request still STALLs).
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "hw/i2c/i2c.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"
#include "sysemu/runstate.h"
#include "hw/core/cpu.h"
#include "sysemu/cpus.h"
#include "../W12/mhi2q_usb_transport.h"
#include "mhi2q_s2530_bridge.h"
#include "mfi_coproc_registers.h"
#include "smsc2530_i2c.c"

OBJECT_DECLARE_SIMPLE_TYPE(Mhi2qS2530BridgeState, MHI2Q_S2530_BRIDGE)

struct Mhi2qS2530BridgeState {
    DeviceState parent_obj;
    DeviceState *usb_fn;
    I2CBus *bus;
    S2530 *core;
    qemu_irq gpio[S2530_GPIO_LINES];
    bool strict, mfi;
    uint32_t por_dir, por_out, gpio_in_mask, gpio_in;
    bool failed;
};

QEMU_BUILD_BUG_ON(S2530_OK != MHI2Q_USB_ACK);
QEMU_BUILD_BUG_ON(S2530_STALL_NACK != MHI2Q_USB_STALL);
QEMU_BUILD_BUG_ON(S2530_STALL_REFUSED != MHI2Q_USB_REFUSED);

static uint64_t br_pc(void *opaque)
{
    (void)opaque;
    return mhi2q_usb_current_pc();
}

static void br_bad(void *opaque, const char *dev, const char *msg, uint64_t pc)
{
    Mhi2qS2530BridgeState *s = opaque;

    error_report("MHI2Q_S2530_UNMODELED dev=%s pc=0x%08" PRIx64 " why=\"%s\"",
                 dev, pc, msg);
    if (!s->strict || s->failed ||
        qemu_shutdown_requested_get() != SHUTDOWN_CAUSE_NONE) {
        return;
    }
    s->failed = true;
    qemu_system_shutdown_request_with_code(SHUTDOWN_CAUSE_GUEST_PANIC, 2);
    if (current_cpu) {
        cpu_stop_current();
    }
}

static void br_gpio(void *opaque, unsigned line, int level)
{
    Mhi2qS2530BridgeState *s = opaque;

    qemu_set_irq(s->gpio[line], level);   /* -1: not driven */
}

static int br_i2c_start(void *opaque, uint8_t addr7, bool recv)
{
    Mhi2qS2530BridgeState *s = opaque;

    return i2c_start_transfer(s->bus, addr7, recv);
}

static int br_i2c_send(void *opaque, uint8_t byte)
{
    Mhi2qS2530BridgeState *s = opaque;

    return i2c_send(s->bus, byte);
}

static uint8_t br_i2c_recv(void *opaque)
{
    Mhi2qS2530BridgeState *s = opaque;

    return i2c_recv(s->bus);
}

static void br_i2c_nack(void *opaque)
{
    Mhi2qS2530BridgeState *s = opaque;

    i2c_nack(s->bus);
}

static void br_i2c_stop(void *opaque)
{
    Mhi2qS2530BridgeState *s = opaque;

    i2c_end_transfer(s->bus);
}

static int br_control(void *opaque, const Mhi2qUsbSetup *u, uint8_t *buf,
                      uint16_t *actual)
{
    Mhi2qS2530BridgeState *s = opaque;
    S2530Setup setup = {
        .bmRequestType = u->bmRequestType, .bRequest = u->bRequest,
        .wValue = u->wValue, .wIndex = u->wIndex, .wLength = u->wLength,
    };

    return s2530_control(s->core, &setup, buf, actual);
}

static void br_event(void *opaque, Mhi2qUsbFnEvent ev)
{
    Mhi2qS2530BridgeState *s = opaque;

    switch (ev) {
    case MHI2Q_USB_EV_PORT_RESET:
        s2530_event(s->core, S2530_EV_PORT_RESET);
        break;
    case MHI2Q_USB_EV_POWER_OFF:
        s2530_event(s->core, S2530_EV_POWER_OFF);
        /* the I2C slaves lose power with the module (INFERRED: the MFi chip
         * is on the module side, it is not on the MMX board photos) */
        bus_cold_reset(BUS(s->bus));
        break;
    case MHI2Q_USB_EV_POWER_ON:
        s2530_event(s->core, S2530_EV_POWER_ON);
        break;
    }
}

static void br_notice(void *opaque, const char *msg)
{
    (void)opaque;
    warn_report("%s", msg);
}

static void br_realize(DeviceState *dev, Error **errp)
{
    Mhi2qS2530BridgeState *s = MHI2Q_S2530_BRIDGE(dev);
    /* hub GPIO power-on values: no hub configuration image (UNKNOWN) unless
     * the caller supplies them */
    S2530Config cfg = { .name = "s2530" };
    S2530Ops ops = {
        .opaque = s, .guest_pc = br_pc, .gpio_out = br_gpio, .bad_access = br_bad,
        .i2c_start = br_i2c_start, .i2c_send = br_i2c_send, .i2c_recv = br_i2c_recv,
        .i2c_nack = br_i2c_nack, .i2c_stop = br_i2c_stop,
        .notice = br_notice,
    };
    Mhi2qUsbFnBackend be = {
        .version = MHI2Q_USB_TRANSPORT_VERSION, .opaque = s,
        .control = br_control, .event = br_event,
    };

    if ((s->por_dir == UINT32_MAX) != (s->por_out == UINT32_MAX)) {
        error_setg(errp, "%s: por-dir and por-out are one input (hub power-on "
                   "GPIO state): give both or neither", TYPE_MHI2Q_S2530_BRIDGE);
        return;
    }
    cfg.por_known = s->por_dir != UINT32_MAX;
    if ((cfg.por_known && ((s->por_dir | s->por_out) >> S2530_GPIO_LINES)) ||
        s->gpio_in_mask >> S2530_GPIO_LINES || (s->gpio_in & ~s->gpio_in_mask)) {
        error_setg(errp, "%s: por-dir/por-out/gpio-in-mask are %d-bit line "
                   "masks and gpio-in must lie inside gpio-in-mask",
                   TYPE_MHI2Q_S2530_BRIDGE, S2530_GPIO_LINES);
        return;
    }
    for (int k = 0; k < 3; k++) {
        cfg.por_dir[k] = cfg.por_known ? s->por_dir >> (8 * k) : 0;
        cfg.por_out[k] = cfg.por_known ? s->por_out >> (8 * k) : 0;
        cfg.ext_in_known[k] = s->gpio_in_mask >> (8 * k);
        cfg.ext_in[k] = s->gpio_in >> (8 * k);
    }
    if (cfg.por_known || s->gpio_in_mask) {
        warn_report("MHI2Q_S2530_GPIO_INPUT caller-supplied hub GPIO inputs "
                    "(labelled, not measured by this model): por-dir=%s%06x "
                    "por-out=%s%06x gpio-in-mask=0x%06x gpio-in=0x%06x",
                    cfg.por_known ? "0x" : "unset ", cfg.por_known ? s->por_dir : 0,
                    cfg.por_known ? "0x" : "unset ", cfg.por_known ? s->por_out : 0,
                    s->gpio_in_mask, s->gpio_in);
    }
    if (!s->usb_fn) {
        error_setg(errp, "%s: link 'usb-fn' to the W12 %s function=hfc2530 is "
                   "required (no USB transport: nothing can enumerate)",
                   TYPE_MHI2Q_S2530_BRIDGE, TYPE_MHI2Q_USB_FN);
        return;
    }
    s->bus = i2c_init_bus(dev, "i2c");
    s->core = s2530_new(&cfg, &ops);
    if (!s->core) {
        error_setg(errp, "%s: core allocation failed", TYPE_MHI2Q_S2530_BRIDGE);
        return;
    }
    if (s->mfi) {
        /* fitted (factory clients use /dev/i2c8:17); properties of the chip
         * (profile, auth-chardev, nreset-pull) come only from -global */
        I2CSlave *mfi = i2c_slave_new(TYPE_MHI2Q_MFI_COPROC, MFI_I2C_ADDR);

        object_property_add_child(OBJECT(dev), "mfi-chip", OBJECT(mfi));
        if (!i2c_slave_realize_and_unref(mfi, s->bus, errp)) {
            return;
        }
        qdev_connect_gpio_out_named(dev, "hub-gpio", S2530_LINE_APPLE_RESET,
                                    qdev_get_gpio_in_named(DEVICE(mfi), "nreset", 0));
    }
    if (!mhi2q_usb_fn_bind(s->usb_fn, &be, errp)) {
        s2530_free(s->core);
        s->core = NULL;
    }
}

static void br_init(Object *obj)
{
    Mhi2qS2530BridgeState *s = MHI2Q_S2530_BRIDGE(obj);

    qdev_init_gpio_out_named(DEVICE(obj), s->gpio, "hub-gpio", S2530_GPIO_LINES);
}

static Property br_props[] = {
    DEFINE_PROP_LINK("usb-fn", Mhi2qS2530BridgeState, usb_fn, TYPE_MHI2Q_USB_FN,
                     DeviceState *),
    DEFINE_PROP_BOOL("strict", Mhi2qS2530BridgeState, strict, true),
    DEFINE_PROP_BOOL("mfi", Mhi2qS2530BridgeState, mfi, true),
    DEFINE_PROP_UINT32("por-dir", Mhi2qS2530BridgeState, por_dir, UINT32_MAX),
    DEFINE_PROP_UINT32("por-out", Mhi2qS2530BridgeState, por_out, UINT32_MAX),
    DEFINE_PROP_UINT32("gpio-in-mask", Mhi2qS2530BridgeState, gpio_in_mask, 0),
    DEFINE_PROP_UINT32("gpio-in", Mhi2qS2530BridgeState, gpio_in, 0),
    DEFINE_PROP_END_OF_LIST(),
};

static const VMStateDescription br_vmstate = {
    .name = TYPE_MHI2Q_S2530_BRIDGE,
    .unmigratable = 1,
};

static void br_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = br_realize;
    dc->vmsd = &br_vmstate;
    dc->desc = "MHI2Q 0424:2530 HFC vendor EP0 I2C/GPIO bridge (W33)";
    device_class_set_props(dc, br_props);
}

static const TypeInfo br_info = {
    .name = TYPE_MHI2Q_S2530_BRIDGE,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(Mhi2qS2530BridgeState),
    .instance_init = br_init,
    .class_init = br_class_init,
};

static void br_register(void)
{
    type_register_static(&br_info);
}

type_init(br_register)
