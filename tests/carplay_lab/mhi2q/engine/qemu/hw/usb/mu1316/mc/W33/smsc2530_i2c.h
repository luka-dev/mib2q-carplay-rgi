/* SPDX-License-Identifier: GPL-2.0-or-later
 * Standalone core (no QEMU headers) of the vendor EP0 interface of the
 * SMSC/Microchip 0424:2530 function behind the 0424:4502 hub port 3 on
 * MU1316, as driven by the factory mediaconnector (CUSBDeviceI2C,
 * sha256 0835732a...).  W12 owns descriptors/enumeration; this core owns
 * the vendor requests of interface 0 and the I2C bus behind them.
 *
 * Requests (EXTRACTED: mediaconnector PCs in docs/work-notes/W33/findings.md;
 * bRequest/wValue layout also match Microchip AN1941 DS00001941B section 4
 * for the USB253x HFC, sha256 4bdf0805..., REFERENCE; its Table 4-4 prints
 * bmRequestType 0x41 for the read, the factory and the USB IN direction use
 * 0xC1):
 *   0x41/0x70 ENTER_PASSTHRU   wValue 0, wLength 0      (0x10f8dc)
 *   0x41/0x71 I2C_WRITE        wValue flags<<8 | addr8  (0x10ee10)
 *   0xC1/0x72 I2C_READ         wValue flags<<8 | addr8|1 (0x10ed98)
 *             flags bit0 STOP, bit1 START, bit2 NACK last byte; factory: 7
 *   0x41/0x03 XDATA write      wValue address, wIndex 0 (0x10effc)
 *   0xC1/0x04 XDATA read       wValue address, wIndex 0 (0x10efb4)
 * I2C NACK -> STALL (AN1941 DS00001941B section 4.3.1 status phase;
 * mediaconnector retries 3x, then the devctl client sees EIO).  Up to 255
 * data bytes per command (AN1941 section 1.1.2).  The bus itself is the
 * caller's (S2530Ops i2c_*: QEMU I2CBus in the QOM wrapper), so slaves are
 * ordinary I2C devices.
 *
 * XDATA: only the GPIO banks the factory touches are modelled, INFERRED
 * from mediaconnector use: direction 0x0831..0x0833, output 0x0835..0x0837,
 * input 0x0839..0x083B (bank = addr & 3, 1..3 -> index 0..2).  Line n is
 * bank*8 + bit.  Line 16 (0x0837 bit0) is the Apple IC reset (written 0 =
 * "reset apple", 1 = "back to normal"); line 17 is set before
 * ENTER_PASSTHRU; lines 19 / 8 are the port 1 / port 2 OTG switches; 0x083A
 * bit2 is a temperature input.
 *
 * The factory's I2C clock set-up after ENTER_PASSTHRU (mediaconnector
 * 0x10ee78: 22-byte write at 0x4800, 0x0844, request 0x05 wValue 0xA000,
 * 0x0844 again) is modelled as what the hub is asked to do:
 *   - XDATA RAM window 0x4800..0x48FF: stored, read back [REF: register
 *     writes cover 0x0000..0xFFFF, AN1940C Table 9 / AN2083A 1.1; window
 *     INFERRED];
 *   - XDATA 0x0844/45: stored and reported, function unknown [INFERRED];
 *   - 0x41/0x05 wValue 0xA000: run the uploaded routine [INFERRED; not in
 *     AN2083A's command list].  A minimal straight-line 8051 subset is
 *     interpreted into a recorded SFR state (value + known bits); TH1 and
 *     the Timer1 overflow rate (60 MHz/12/(256-TH1), REF AN2083A 5.2) are
 *     reported.  The SCL divisor is UNKNOWN (AN1941B 1.2 documents only the
 *     fixed 62.5 kHz default) and the I2C here is transaction-level: no
 *     timing effect.  Any other opcode, a jump, unwritten RAM or the end of
 *     the window refuses visibly.
 * Every other request/address is refused.
 *
 * Hub GPIO power-on values come from the hub configuration (not available
 * locally): zero-initialised config means UNKNOWN and such reads are refused.
 */
#ifndef MHI2Q_SMSC2530_I2C_H
#define MHI2Q_SMSC2530_I2C_H

#include <stdbool.h>
#include <stdint.h>

#define S2530_I2C_MAX_LEN 255   /* AN1941 section 1.1.2 */
#define S2530_GPIO_LINES 24
#define S2530_LINE_APPLE_RESET 16
#define S2530_RAM_BASE 0x4800u
#define S2530_RAM_SIZE 0x100u

typedef struct S2530Byte {
    uint8_t v, known;                 /* value and mask of known bits */
} S2530Byte;

/* same meaning as QEMU enum i2c_event */
typedef enum {
    S2530_I2C_START_RECV,
    S2530_I2C_START_SEND,
    S2530_I2C_FINISH,
    S2530_I2C_NACK,
} S2530I2CEvent;

typedef struct S2530Config {
    const char *name;                 /* diagnostics */
    bool por_known;                   /* hub GPIO power-on dir/out given */
    uint8_t por_dir[3], por_out[3];
    uint8_t ext_in_known[3], ext_in[3]; /* undriven input levels, per bit */
} S2530Config;

/* The I2C bus behind the bridge, QEMU i2c_* shape (hw/i2c/core.c):
 * start/send return 0 when the slave ACKs. */
typedef struct S2530Ops {
    void *opaque;
    uint64_t (*guest_pc)(void *opaque);  /* PC behind the USB transfer, 0 if unknown */
    void (*gpio_out)(void *opaque, unsigned line, int level); /* 0/1, -1 not driven */
    void (*bad_access)(void *opaque, const char *dev, const char *msg, uint64_t pc);
    int (*i2c_start)(void *opaque, uint8_t addr7, bool recv);
    int (*i2c_send)(void *opaque, uint8_t byte);
    uint8_t (*i2c_recv)(void *opaque);
    void (*i2c_nack)(void *opaque);      /* master NACK of the last read byte */
    void (*i2c_stop)(void *opaque);      /* STOP: ends the transfer */
    void (*notice)(void *opaque, const char *msg);  /* optional: labelled notices */
} S2530Ops;

/* USB-side events (W12 transport contract v1, Mhi2qUsbFnEvent) */
typedef enum {
    S2530_EV_PORT_RESET,  /* STOP + leave pass-through; XDATA/GPIO kept (ASSUME) */
    S2530_EV_POWER_OFF,   /* STOP, lines undriven, every request refused */
    S2530_EV_POWER_ON,    /* hub power-on: s2530_reset() */
} S2530Event;

typedef struct S2530Setup {
    uint8_t bmRequestType, bRequest;
    uint16_t wValue, wIndex, wLength;
} S2530Setup;

enum {
    S2530_OK = 0,              /* status stage ACK */
    S2530_STALL_NACK = -1,     /* I2C slave did not ACK: legitimate STALL */
    S2530_STALL_REFUSED = -2,  /* not modelled: bad_access reported, STALL */
};

typedef struct S2530 S2530;

/* NULL if an i2c_* op is missing: the bridge does not exist without its bus */
S2530 *s2530_new(const S2530Config *cfg, const S2530Ops *ops);
void s2530_free(S2530 *b);
void s2530_reset(S2530 *b);        /* hub power-on */
void s2530_event(S2530 *b, S2530Event ev);
/* OUT: buf holds wLength bytes.  IN: buf has room for wLength, *actual set. */
int s2530_control(S2530 *b, const S2530Setup *s, uint8_t *buf, uint16_t *actual);
/* recorded 8051 direct-space byte (SFRs at 0x80..0xFF), for tests/observers */
S2530Byte s2530_sfr(const S2530 *b, uint8_t addr);

#endif
