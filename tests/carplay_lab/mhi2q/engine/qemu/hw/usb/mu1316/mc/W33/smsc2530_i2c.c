/* SPDX-License-Identifier: GPL-2.0-or-later
 * 0424:2530 vendor EP0 I2C pass-through + GPIO XDATA core.  See header.
 */
#include "smsc2530_i2c.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RT_OUT 0x41   /* vendor, interface, host-to-device */
#define RT_IN  0xC1

#define FL_STOP  0x01
#define FL_START 0x02
#define FL_NACK  0x04

struct S2530 {
    S2530Config cfg;
    S2530Ops ops;
    bool powered;
    bool passthru;
    int cur;              /* addressed 7-bit slave, -1 idle */
    bool cur_recv;
    uint8_t dir[3], out[3];
    bool dir_known[3], out_known[3];
    int line[S2530_GPIO_LINES];   /* last reported level, -1 not driven */
    uint8_t ram[S2530_RAM_SIZE];  /* XDATA RAM window, see header */
    bool ram_known[S2530_RAM_SIZE];
    uint8_t r844[2];              /* XDATA 0x0844/45: stored, function unknown */
    bool r844_known[2];
    S2530Byte mem[256];           /* 8051 direct space as far as a routine set it */
};

static void refuse(S2530 *b, const char *fmt, ...)
{
    char msg[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    uint64_t pc = b->ops.guest_pc ? b->ops.guest_pc(b->ops.opaque) : 0;
    if (b->ops.bad_access) {
        b->ops.bad_access(b->ops.opaque, b->cfg.name, msg, pc);
    }
}

static void notice(S2530 *b, const char *fmt, ...)
{
    char msg[320];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (b->ops.notice) {
        b->ops.notice(b->ops.opaque, msg);
    }
}

static void update_lines(S2530 *b)
{
    for (unsigned n = 0; n < S2530_GPIO_LINES; n++) {
        unsigned k = n / 8, m = 1u << (n % 8);
        int lv = -1;
        if (b->dir_known[k] && (b->dir[k] & m) && b->out_known[k]) {
            lv = !!(b->out[k] & m);
        }
        if (lv != b->line[n]) {
            b->line[n] = lv;
            if (b->ops.gpio_out) {
                b->ops.gpio_out(b->ops.opaque, n, lv);
            }
        }
    }
}

S2530 *s2530_new(const S2530Config *cfg, const S2530Ops *ops)
{
    if (!ops->i2c_start || !ops->i2c_send || !ops->i2c_recv || !ops->i2c_nack ||
        !ops->i2c_stop) {
        return NULL;
    }
    S2530 *b = calloc(1, sizeof(*b));
    if (!b) {
        return NULL;
    }
    b->cfg = *cfg;
    b->ops = *ops;
    b->cur = -1;
    for (unsigned n = 0; n < S2530_GPIO_LINES; n++) {
        b->line[n] = -1;
    }
    s2530_reset(b);
    return b;
}

void s2530_free(S2530 *b)
{
    free(b);
}

static void bus_stop(S2530 *b)
{
    if (b->cur >= 0) {
        b->ops.i2c_stop(b->ops.opaque);
        b->cur = -1;
    }
}

void s2530_reset(S2530 *b)
{
    bus_stop(b);
    b->powered = true;
    b->passthru = false;
    for (int k = 0; k < 3; k++) {
        b->dir[k] = b->cfg.por_dir[k];
        b->out[k] = b->cfg.por_out[k];
        b->dir_known[k] = b->out_known[k] = b->cfg.por_known;
    }
    /* hub power-on: RAM contents and the 8051 state are unknown again */
    memset(b->ram_known, 0, sizeof(b->ram_known));
    memset(b->r844_known, 0, sizeof(b->r844_known));
    memset(b->mem, 0, sizeof(b->mem));
    update_lines(b);
}

void s2530_event(S2530 *b, S2530Event ev)
{
    switch (ev) {
    case S2530_EV_PORT_RESET:
        bus_stop(b);
        b->passthru = false;   /* ASSUME: guest re-sends 0x70 after attach */
        break;
    case S2530_EV_POWER_OFF:
        bus_stop(b);
        b->powered = b->passthru = false;
        for (int k = 0; k < 3; k++) {
            b->dir_known[k] = b->out_known[k] = false;
        }
        update_lines(b);       /* all lines undriven */
        break;
    case S2530_EV_POWER_ON:
        s2530_reset(b);
        break;
    }
}

/* START (or continue) a transfer; returns S2530_OK / NACK / REFUSED */
static int i2c_begin(S2530 *b, uint8_t flags, uint8_t addr8, bool recv)
{
    int addr7 = addr8 >> 1;
    if (!(flags & FL_START)) {
        if (b->cur != addr7 || b->cur_recv != recv) {
            refuse(b, "I2C %s without START outside a matching transfer (addr8 %#04x)",
                   recv ? "read" : "write", addr8);
            return S2530_STALL_REFUSED;
        }
        return S2530_OK;
    }
    if (b->cur >= 0 && b->cur != addr7) {
        bus_stop(b);   /* repeated START to another address: QEMU would not rescan */
    }
    if (b->ops.i2c_start(b->ops.opaque, (uint8_t)addr7, recv)) {
        b->cur = addr7;
        bus_stop(b);   /* address NACK: ASSUME the bridge issues STOP */
        return S2530_STALL_NACK;
    }
    b->cur = addr7;
    b->cur_recv = recv;
    return S2530_OK;
}

static int i2c_check(S2530 *b, const S2530Setup *s, bool recv)
{
    uint8_t flags = s->wValue >> 8, addr8 = s->wValue & 0xff;
    if (s->bmRequestType != (recv ? RT_IN : RT_OUT) || s->wIndex != 0 ||
        (flags & ~(FL_STOP | FL_START | FL_NACK)) || (addr8 & 1) != recv ||
        s->wLength > S2530_I2C_MAX_LEN || !s->wLength) {
        refuse(b, "I2C %s request rt %#04x wValue %#06x wIndex %#06x wLength %u not modelled",
               recv ? "read" : "write", s->bmRequestType, s->wValue, s->wIndex, s->wLength);
        return S2530_STALL_REFUSED;
    }
    if (!b->passthru) {
        refuse(b, "I2C %s before ENTER_PASSTHRU (0x70): device behaviour unknown",
               recv ? "read" : "write");
        return S2530_STALL_REFUSED;
    }
    return i2c_begin(b, flags, addr8, recv);
}

static int i2c_write(S2530 *b, const S2530Setup *s, const uint8_t *buf)
{
    int r = i2c_check(b, s, false);
    if (r) {
        return r;
    }
    for (unsigned i = 0; i < s->wLength; i++) {
        if (b->ops.i2c_send(b->ops.opaque, buf[i])) {
            bus_stop(b);           /* ASSUME: bridge issues STOP after NACK */
            return S2530_STALL_NACK;
        }
    }
    if ((s->wValue >> 8) & FL_STOP) {
        bus_stop(b);
    }
    return S2530_OK;
}

static int i2c_read(S2530 *b, const S2530Setup *s, uint8_t *buf, uint16_t *actual)
{
    int r = i2c_check(b, s, true);
    if (r) {
        return r;
    }
    for (unsigned i = 0; i < s->wLength; i++) {
        buf[i] = b->ops.i2c_recv(b->ops.opaque);
    }
    /* Zero-length transfers are refused in i2c_check: the factory register
     * read is DCMD_I2C_SEND [reg] then DCMD_I2C_RECV n (n >= 1), so a 0-byte
     * read is never issued and its USB2530 behaviour is unproven. */
    if ((s->wValue >> 8) & FL_NACK) {
        b->ops.i2c_nack(b->ops.opaque);
    }
    if ((s->wValue >> 8) & FL_STOP) {
        bus_stop(b);
    }
    *actual = s->wLength;
    return S2530_OK;
}

/* XDATA GPIO: 0 = dir, 1 = out, 2 = in; bank index via *k.  -1 unknown addr */
static int gpio_reg(uint32_t a, int *k)
{
    if (a < 0x0831 || a > 0x083b || (a & 3) == 0) {
        return -1;
    }
    *k = (a & 3) - 1;
    return (a - 0x0830) / 4;
}

static int gpio_in(S2530 *b, int k, uint8_t *v)
{
    uint8_t driven = b->dir[k], ext = (uint8_t)~driven;
    if (!b->dir_known[k] || (driven && !b->out_known[k]) ||
        (ext & b->cfg.ext_in_known[k]) != ext) {
        return -1;
    }
    *v = (b->out[k] & driven) | (b->cfg.ext_in[k] & ext);
    return 0;
}

/* R1: XDATA RAM window 0x4800..0x48FF [REF AN1940C Table 9 / AN2083A 1.1:
 * register writes address the whole 64 KB XDATA space; the window itself is
 * INFERRED from the factory's single use].  R2: XDATA 0x0844/45, written
 * around request 0x05, function unknown [INFERRED: stored, no effect].
 * A byte that was never written is unknown and its read refuses. */
static int xdata_store(S2530 *b, const S2530Setup *s, uint8_t *buf, uint16_t *actual, bool rd)
{
    bool ram = s->wValue >= S2530_RAM_BASE;
    uint32_t base = ram ? S2530_RAM_BASE : 0x0844, size = ram ? S2530_RAM_SIZE : 2;
    uint32_t off = s->wValue - base;
    uint8_t *v = ram ? b->ram : b->r844;
    bool *known = ram ? b->ram_known : b->r844_known;

    if (off + s->wLength > size) {
        refuse(b, "XDATA %s %#06x (wLength %u) not modelled",
               rd ? "read" : "write", (unsigned)s->wValue, s->wLength);
        return S2530_STALL_REFUSED;
    }
    for (unsigned i = 0; rd && i < s->wLength; i++) {
        if (!known[off + i]) {
            refuse(b, "XDATA read %#06x: never written, value unknown",
                   (unsigned)(s->wValue + i));
            return S2530_STALL_REFUSED;
        }
    }
    if (rd) {
        memcpy(buf, v + off, s->wLength);
        *actual = s->wLength;
        return S2530_OK;
    }
    memcpy(v + off, buf, s->wLength);
    memset(known + off, 1, s->wLength);
    if (!ram) {
        notice(b, "MHI2Q_S2530_XDATA_0844 write %#06x len %u first byte %#04x: "
               "undocumented register, function unknown (INFERRED: stored, no "
               "modelled effect)", (unsigned)s->wValue, s->wLength, buf[0]);
    }
    return S2530_OK;
}

/* R3 [INFERRED]: request 0x05 wValue 0xA000 = run the routine the host
 * uploaded at the start of the RAM window.  The request is not in Microchip's
 * command lists (AN2083A); the factory sends it right after the upload.
 * Only straight-line register code is interpreted: MOV direct,#imm;
 * ANL/ORL direct,#imm; ANL/ORL A,#imm; MOV A,direct; MOV direct,A;
 * MOV Rn,direct; MOV A,Rn; MOV Rn,A; SETB/CLR bit; RET.  Rn is direct n
 * (register bank 0, as the factory routine itself mixes R7 and direct 07h).
 * Bytes carry a known-bit mask, since the hub firmware's prior SFR values
 * are unknown.  Anything else refuses with opcode and address; the SFR
 * state is updated only when the routine reaches RET. */
enum { SFR_ACC = 0xE0, SFR_TCON = 0x88, SFR_TMOD = 0x89, SFR_TH1 = 0x8D };

static int run_routine(S2530 *b)
{
    S2530Byte m[256];
    unsigned pc = 0;

    memcpy(m, b->mem, sizeof(m));
    for (unsigned steps = 0; steps < S2530_RAM_SIZE; steps++) {
        uint8_t op, a1 = 0, a2 = 0;
        unsigned len;

        if (pc >= S2530_RAM_SIZE || !b->ram_known[pc]) {
            refuse(b, "request 0x05: routine runs into %s at %#06x",
                   pc >= S2530_RAM_SIZE ? "the end of the RAM window" : "unwritten RAM",
                   S2530_RAM_BASE + pc);
            return S2530_STALL_REFUSED;
        }
        op = b->ram[pc];
        len = op == 0x75 || op == 0x53 || op == 0x43 ? 3 :
              op == 0x22 || (op & 0xf8) == 0xe8 || (op & 0xf8) == 0xf8 ? 1 :
              op == 0x54 || op == 0x44 || op == 0xe5 || op == 0xf5 || op == 0xd2 ||
              op == 0xc2 || (op & 0xf8) == 0xa8 ? 2 : 0;
        if (!len || pc + len > S2530_RAM_SIZE ||
            (len > 1 && !b->ram_known[pc + 1]) || (len > 2 && !b->ram_known[pc + 2])) {
            refuse(b, "request 0x05: 8051 opcode %#04x at %#06x not interpreted",
                   op, S2530_RAM_BASE + pc);
            return S2530_STALL_REFUSED;
        }
        if (len > 1) {
            a1 = b->ram[pc + 1];
        }
        if (len > 2) {
            a2 = b->ram[pc + 2];
        }
        pc += len;
        if (op == 0x22) {                                   /* RET */
            memcpy(b->mem, m, sizeof(m));
            return S2530_OK;
        } else if (op == 0x75) {                            /* MOV direct,#imm */
            m[a1].v = a2;
            m[a1].known = 0xff;
        } else if (op == 0x53 || op == 0x54) {              /* ANL direct|A,#imm */
            S2530Byte *d = &m[op == 0x53 ? a1 : SFR_ACC];
            uint8_t imm = op == 0x53 ? a2 : a1;
            d->v &= imm;
            d->known |= (uint8_t)~imm;
        } else if (op == 0x43 || op == 0x44) {              /* ORL direct|A,#imm */
            S2530Byte *d = &m[op == 0x43 ? a1 : SFR_ACC];
            uint8_t imm = op == 0x43 ? a2 : a1;
            d->v |= imm;
            d->known |= imm;
        } else if (op == 0xe5) {                            /* MOV A,direct */
            m[SFR_ACC] = m[a1];
        } else if (op == 0xf5) {                            /* MOV direct,A */
            m[a1] = m[SFR_ACC];
        } else if ((op & 0xf8) == 0xa8) {                   /* MOV Rn,direct */
            m[op & 7] = m[a1];
        } else if ((op & 0xf8) == 0xe8) {                   /* MOV A,Rn */
            m[SFR_ACC] = m[op & 7];
        } else if ((op & 0xf8) == 0xf8) {                   /* MOV Rn,A */
            m[op & 7] = m[SFR_ACC];
        } else {                                            /* SETB / CLR bit */
            S2530Byte *d = &m[a1 & 0x80 ? a1 & 0xf8 : 0x20 + (a1 >> 3)];
            uint8_t bit = 1u << (a1 & 7);
            d->v = op == 0xd2 ? d->v | bit : d->v & (uint8_t)~bit;
            d->known |= bit;
        }
    }
    refuse(b, "request 0x05: routine does not return");
    return S2530_STALL_REFUSED;
}

static int run_request(S2530 *b)
{
    int r = run_routine(b);
    const S2530Byte *th1 = &b->mem[SFR_TH1];
    char hz[32] = "UNKNOWN";

    if (r != S2530_OK) {
        return r;
    }
    if (th1->known == 0xff) {
        /* 60 MHz core, Timer1 overflow = f/12/(256-TH1): REF AN2083A 5.2 */
        snprintf(hz, sizeof(hz), "%u", 60000000u / 12u / (256u - th1->v));
    }
    notice(b, "MHI2Q_S2530_ROUTINE request 0x05/0xa000 ran the uploaded routine "
           "(INFERRED, request undocumented): TH1=%#04x/%#04x TMOD=%#04x/%#04x "
           "TCON=%#04x/%#04x SFR_DC=%#04x/%#04x (value/known-bits) "
           "timer1-overflow-hz=%s (60 MHz/12/(256-TH1), REF AN2083A 5.2); "
           "I2C SCL divisor UNKNOWN, no timing effect in this model",
           th1->v, th1->known, b->mem[SFR_TMOD].v, b->mem[SFR_TMOD].known,
           b->mem[SFR_TCON].v, b->mem[SFR_TCON].known,
           b->mem[0xDC].v, b->mem[0xDC].known, hz);
    return S2530_OK;
}

static int xdata(S2530 *b, const S2530Setup *s, uint8_t *buf, uint16_t *actual, bool rd)
{
    if (s->bmRequestType != (rd ? RT_IN : RT_OUT) || s->wIndex != 0 || s->wLength == 0) {
        refuse(b, "XDATA %s rt %#04x wValue %#06x wIndex %#06x wLength %u not modelled",
               rd ? "read" : "write", s->bmRequestType, s->wValue, s->wIndex, s->wLength);
        return S2530_STALL_REFUSED;
    }
    if (s->wValue >= S2530_RAM_BASE || (s->wValue >= 0x0844 && s->wValue <= 0x0845)) {
        return xdata_store(b, s, buf, actual, rd);
    }
    /* validate every byte first: all-or-nothing */
    for (unsigned i = 0; i < s->wLength; i++) {
        uint32_t a = s->wValue + i;
        int k, t = gpio_reg(a, &k);
        uint8_t v;
        if (t < 0 || (!rd && t == 2)) {
            refuse(b, "XDATA %s %#06x (wLength %u) not modelled",
                   rd ? "read" : "write", (unsigned)a, s->wLength);
            return S2530_STALL_REFUSED;
        }
        if (rd && ((t == 0 && !b->dir_known[k]) || (t == 1 && !b->out_known[k]) ||
                   (t == 2 && gpio_in(b, k, &v)))) {
            refuse(b, "XDATA read %#06x: hub GPIO value unknown (no POR/board input level)",
                   (unsigned)a);
            return S2530_STALL_REFUSED;
        }
    }
    for (unsigned i = 0; i < s->wLength; i++) {
        int k, t = gpio_reg(s->wValue + i, &k);
        if (rd) {
            uint8_t v = 0;
            if (t == 2) {
                gpio_in(b, k, &v);
            }
            buf[i] = t == 0 ? b->dir[k] : t == 1 ? b->out[k] : v;
        } else if (t == 0) {
            b->dir[k] = buf[i];
            b->dir_known[k] = true;
        } else {
            b->out[k] = buf[i];
            b->out_known[k] = true;
        }
    }
    if (rd) {
        *actual = s->wLength;
    } else {
        update_lines(b);
    }
    return S2530_OK;
}

int s2530_control(S2530 *b, const S2530Setup *s, uint8_t *buf, uint16_t *actual)
{
    *actual = 0;
    if (!b->powered) {
        refuse(b, "request %#04x/%#04x while the module is unpowered",
               s->bmRequestType, s->bRequest);
        return S2530_STALL_REFUSED;
    }
    switch (s->bRequest) {
    case 0x70:
        if (s->bmRequestType != RT_OUT || s->wValue || s->wIndex || s->wLength) {
            break;   /* only the factory form (wValue 0) is known for USB2530 */
        }
        b->passthru = true;
        return S2530_OK;
    case 0x71:
        return i2c_write(b, s, buf);
    case 0x72:
        return i2c_read(b, s, buf, actual);
    case 0x05:
        if (s->bmRequestType != RT_OUT || s->wValue != 0xA000 || s->wIndex || s->wLength) {
            break;   /* only the factory form is known */
        }
        return run_request(b);
    case 0x03:
        return xdata(b, s, buf, actual, false);
    case 0x04:
        return xdata(b, s, buf, actual, true);
    }
    refuse(b, "vendor request rt %#04x bRequest %#04x wValue %#06x wIndex %#06x wLength %u not modelled",
           s->bmRequestType, s->bRequest, s->wValue, s->wIndex, s->wLength);
    return S2530_STALL_REFUSED;
}

S2530Byte s2530_sfr(const S2530 *b, uint8_t addr)
{
    return b->mem[addr];
}
