/* SPDX-License-Identifier: GPL-2.0-or-later
 * Lab stand-in for an iPhone on a MediaConnector hub port, before USB role
 * switch. It answers exactly what stock MU1316 mediaconnector sends to an Apple
 * device (RE: scratchpad/re-mc-apple.md, request table 0x128d34):
 *   C0 53 wValue 0 wLength 4  CarPlay capability: 01 00 00 00 (bit 0 = capable)
 *   40 51 wValue 1            role switch: ACK, then leave the hub port, as a
 *                             real iPhone does before it comes back as USB host
 *   40 40 wValue N            charging current: ACK
 * Everything else that is not standard enumeration STALLs. The phone side after
 * the switch (host on the Audi OTG port) is played by the lab harness.
 * Identity: Apple VID, PID 0x12A8 as the owned vphone reports; the serial is the
 * standard 'serial' property (mediaconnector requires printable ASCII).
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "hw/usb.h"
#include "../desc.h"

#define TYPE_MHI2Q_APPLE_PHONE "mhi2q-apple-phone"
OBJECT_DECLARE_SIMPLE_TYPE(Mhi2qApplePhone, MHI2Q_APPLE_PHONE)

struct Mhi2qApplePhone {
    USBDevice dev;
    QEMUTimer *detach;
};

enum { STR_MANUFACTURER = 1, STR_PRODUCT, STR_SERIALNUMBER, STR_CONFIG };

static const USBDescStrings desc_strings = {
    [STR_MANUFACTURER] = "Apple Inc.",
    [STR_PRODUCT] = "iPhone",
    [STR_SERIALNUMBER] = "MHI2QLABPHONE",
    [STR_CONFIG] = "PTP",
};

/* Configuration 1, interface 0: the PTP function an iPhone exposes first. */
static const USBDescIface desc_iface = {
    .bInterfaceNumber = 0,
    .bNumEndpoints = 3,
    .bInterfaceClass = USB_CLASS_STILL_IMAGE,
    .bInterfaceSubClass = 0x01,
    .bInterfaceProtocol = 0x01,
    .eps = (USBDescEndpoint[]) {
        { .bEndpointAddress = USB_DIR_IN | 0x01, .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = 512 },
        { .bEndpointAddress = USB_DIR_OUT | 0x02, .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = 512 },
        { .bEndpointAddress = USB_DIR_IN | 0x03, .bmAttributes = USB_ENDPOINT_XFER_INT, .wMaxPacketSize = 64, .bInterval = 8 },
    },
};

static const USBDescDevice desc_device = {
    .bcdUSB = 0x0200,
    .bMaxPacketSize0 = 64,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces = 1,
            .bConfigurationValue = 1,
            .iConfiguration = STR_CONFIG,
            .bmAttributes = USB_CFG_ATT_ONE,
            .bMaxPower = 250,
            .nif = 1,
            .ifs = &desc_iface,
        },
    },
};

static const USBDesc desc_apple = {
    .id = {
        .idVendor = 0x05ac,
        .idProduct = 0x12a8,
        .bcdDevice = 0x1101,
        .iManufacturer = STR_MANUFACTURER,
        .iProduct = STR_PRODUCT,
        .iSerialNumber = STR_SERIALNUMBER,
    },
    .full = &desc_device,
    .high = &desc_device,
    .str = desc_strings,
};

static void apple_leave_port(void *opaque)
{
    Mhi2qApplePhone *s = opaque;

    info_report("MHI2Q_APPLE_ROLE_SWITCH phone leaves the hub port to become USB host");
    usb_device_detach(&s->dev);
}

static void apple_handle_control(USBDevice *dev, USBPacket *p, int request,
                                 int value, int index, int length, uint8_t *data)
{
    Mhi2qApplePhone *s = MHI2Q_APPLE_PHONE(dev);

    if (usb_desc_handle_control(dev, p, request, value, index, length, data) >= 0) {
        return;
    }
    switch (request) {
    case VendorDeviceRequest | 0x53:
        if (value || index || length < 4) {
            break;
        }
        memcpy(data, "\x01\x00\x00\x00", 4);
        p->actual_length = 4;
        info_report("MHI2Q_APPLE_CARPLAY_CAPABILITY answered capable");
        return;
    case VendorDeviceOutRequest | 0x51:
        info_report("MHI2Q_APPLE_ROLE_SWITCH request wValue=%d", value);
        if (value) {
            timer_mod(s->detach, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 100);
        }
        return;
    case VendorDeviceOutRequest | 0x40:
        info_report("MHI2Q_APPLE_CHARGING current=%d", value);
        return;
    }
    p->status = USB_RET_STALL;
}

static void apple_handle_data(USBDevice *dev, USBPacket *p)
{
    p->status = USB_RET_NAK;    /* no PTP session in the lab */
}

static void apple_realize(USBDevice *dev, Error **errp)
{
    Mhi2qApplePhone *s = MHI2Q_APPLE_PHONE(dev);

    usb_desc_create_serial(dev);
    usb_desc_init(dev);
    s->detach = timer_new_ms(QEMU_CLOCK_VIRTUAL, apple_leave_port, s);
}

static void apple_unrealize(USBDevice *dev)
{
    timer_free(MHI2Q_APPLE_PHONE(dev)->detach);
}

static void apple_class_init(ObjectClass *klass, void *data)
{
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);

    uc->product_desc = "MHI2Q lab iPhone (pre role switch)";
    uc->usb_desc = &desc_apple;
    uc->realize = apple_realize;
    uc->unrealize = apple_unrealize;
    uc->handle_control = apple_handle_control;
    uc->handle_data = apple_handle_data;
}

static const TypeInfo apple_info = {
    .name = TYPE_MHI2Q_APPLE_PHONE,
    .parent = TYPE_USB_DEVICE,
    .instance_size = sizeof(Mhi2qApplePhone),
    .class_init = apple_class_init,
};

static void apple_register(void)
{
    type_register_static(&apple_info);
}

type_init(apple_register)
