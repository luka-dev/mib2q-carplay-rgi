/*
 * Virtual keypad MMIO device for the ARM 'virt' machine.
 *
 * A simple sysbus MMIO device with a chardev (socket) frontend: a host GUI
 * connects to the chardev and writes raw bytes; each byte is one keypad event
 * code pushed into a FIFO and signalled to the guest via an IRQ. The guest
 * reads the events through MMIO registers.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation; either version 2 or (at your option) any later
 * version.
 */

#ifndef HW_MISC_VIRT_KEYPAD_H
#define HW_MISC_VIRT_KEYPAD_H

#include "hw/sysbus.h"
#include "chardev/char-fe.h"
#include "qom/object.h"

#define TYPE_VIRT_KEYPAD "virt-keypad"

/*
 * The QOM cast macro is named VIRT_KEYPAD_DEV (not VIRT_KEYPAD) to avoid
 * colliding with the VIRT_KEYPAD memmap/irqmap enum entry in hw/arm/virt.h.
 * OBJECT_DECLARE_SIMPLE_TYPE derives the type name from the macro stem as
 * TYPE_##stem, so alias it to our type string here.
 */
#define TYPE_VIRT_KEYPAD_DEV TYPE_VIRT_KEYPAD
OBJECT_DECLARE_SIMPLE_TYPE(VirtKeypadState, VIRT_KEYPAD_DEV)

#define VIRT_KEYPAD_FIFO_SIZE 256

/* MMIO register map (32-bit, little-endian) */
#define VIRT_KEYPAD_REG_STATUS 0x00  /* R: bit0 = FIFO non-empty            */
#define VIRT_KEYPAD_REG_DATA   0x04  /* R: pop one byte (0 if empty)        */
#define VIRT_KEYPAD_REG_ID     0x08  /* R: magic 'KPQD' = 0x4B505144        */

#define VIRT_KEYPAD_ID_MAGIC   0x4B505144  /* 'KPQD' */

struct VirtKeypadState {
    SysBusDevice parent;

    MemoryRegion mmio;
    qemu_irq irq;
    CharBackend chr;

    uint8_t fifo[VIRT_KEYPAD_FIFO_SIZE];
    uint32_t head;
    uint32_t tail;
    uint32_t count;
};

#endif /* HW_MISC_VIRT_KEYPAD_H */
