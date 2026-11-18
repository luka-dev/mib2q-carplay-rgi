/*
 * Virtual keypad MMIO device for the ARM 'virt' machine.
 *
 * A sysbus MMIO device at a fixed base with a chardev (socket) frontend.
 * The host connects to the chardev and writes raw bytes; each byte is one
 * keypad event code that is pushed into a FIFO and signalled via an IRQ.
 * The guest reads the events out via MMIO.
 *
 * Register map (32-bit, little-endian):
 *   0x00 STATUS (R): bit0 = FIFO non-empty (data available)
 *   0x04 DATA   (R): pop one byte from the FIFO (0 if empty); the IRQ is
 *                    deasserted once the FIFO drains to empty
 *   0x08 ID     (R): magic 0x4B505144 ('KPQD') for guest probing
 * Writes are accepted as an ACK and lower the IRQ.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation; either version 2 or (at your option) any later
 * version.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/irq.h"
#include "hw/sysbus.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "chardev/char-fe.h"
#include "hw/misc/virt_keypad.h"

static void virt_keypad_update_irq(VirtKeypadState *s)
{
    qemu_set_irq(s->irq, s->count > 0);
}

static uint64_t virt_keypad_read(void *opaque, hwaddr offset, unsigned size)
{
    VirtKeypadState *s = opaque;
    uint32_t val = 0;

    switch (offset) {
    case VIRT_KEYPAD_REG_STATUS:
        val = (s->count > 0) ? 1 : 0;
        break;
    case VIRT_KEYPAD_REG_DATA:
        if (s->count > 0) {
            val = s->fifo[s->head];
            s->head = (s->head + 1) % VIRT_KEYPAD_FIFO_SIZE;
            s->count--;
            /* Reading the last byte deasserts the IRQ. */
            virt_keypad_update_irq(s);
            /* The FIFO has room again; let the chardev resume. */
            qemu_chr_fe_accept_input(&s->chr);
        }
        break;
    case VIRT_KEYPAD_REG_ID:
        val = VIRT_KEYPAD_ID_MAGIC;
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "%s: bad read offset 0x%" HWADDR_PRIx "\n",
                      __func__, offset);
        break;
    }

    return val;
}

static void virt_keypad_write(void *opaque, hwaddr offset,
                              uint64_t value, unsigned size)
{
    VirtKeypadState *s = opaque;

    switch (offset) {
    case VIRT_KEYPAD_REG_STATUS:
    case VIRT_KEYPAD_REG_DATA:
        /* Treat any write as an ACK: lower the IRQ. */
        qemu_irq_lower(s->irq);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "%s: bad write offset 0x%" HWADDR_PRIx "\n",
                      __func__, offset);
        break;
    }
}

static const MemoryRegionOps virt_keypad_ops = {
    .read = virt_keypad_read,
    .write = virt_keypad_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static int virt_keypad_can_receive(void *opaque)
{
    VirtKeypadState *s = opaque;

    /* Accept as many bytes as we have free FIFO slots. */
    return VIRT_KEYPAD_FIFO_SIZE - s->count;
}

static void virt_keypad_receive(void *opaque, const uint8_t *buf, int size)
{
    VirtKeypadState *s = opaque;
    int i;

    for (i = 0; i < size; i++) {
        if (s->count >= VIRT_KEYPAD_FIFO_SIZE) {
            /* FIFO full: drop the byte. */
            break;
        }
        s->fifo[s->tail] = buf[i];
        s->tail = (s->tail + 1) % VIRT_KEYPAD_FIFO_SIZE;
        s->count++;
    }

    /* Temporary trace for the smoke test (safe to leave in). */
    fprintf(stderr, "virt-keypad: received %d byte(s), fifo count=%u, "
            "first=0x%02x\n", size, s->count, size > 0 ? buf[0] : 0);

    /* Pulse/raise the IRQ to tell the guest data is available. */
    virt_keypad_update_irq(s);
}

static void virt_keypad_event(void *opaque, QEMUChrEvent event)
{
    /* Nothing to do on open/close/break for now. */
}

static void virt_keypad_realize(DeviceState *dev, Error **errp)
{
    VirtKeypadState *s = VIRT_KEYPAD_DEV(dev);

    memory_region_init_io(&s->mmio, OBJECT(dev), &virt_keypad_ops, s,
                          "virt-keypad", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq);

    qemu_chr_fe_set_handlers(&s->chr,
                             virt_keypad_can_receive,
                             virt_keypad_receive,
                             virt_keypad_event,
                             NULL, s, NULL, true);
}

static void virt_keypad_reset(DeviceState *dev)
{
    VirtKeypadState *s = VIRT_KEYPAD_DEV(dev);

    s->head = 0;
    s->tail = 0;
    s->count = 0;
    qemu_irq_lower(s->irq);
}

static Property virt_keypad_properties[] = {
    DEFINE_PROP_CHR("chardev", VirtKeypadState, chr),
    DEFINE_PROP_END_OF_LIST(),
};

static void virt_keypad_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Virtual keypad MMIO device (socket-backed event injector)";
    dc->realize = virt_keypad_realize;
    dc->reset = virt_keypad_reset;
    device_class_set_props(dc, virt_keypad_properties);
}

static const TypeInfo virt_keypad_info = {
    .name          = TYPE_VIRT_KEYPAD,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(VirtKeypadState),
    .class_init    = virt_keypad_class_init,
};

static void virt_keypad_register_types(void)
{
    type_register_static(&virt_keypad_info);
}

type_init(virt_keypad_register_types)
