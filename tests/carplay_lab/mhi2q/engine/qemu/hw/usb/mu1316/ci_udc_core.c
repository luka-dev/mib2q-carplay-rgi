/* SPDX-License-Identifier: GPL-2.0-or-later
 * W12 ChipIdea device-controller core; see ci_udc_core.h for sources.
 * Labels: EX = EXTRACTED from ci.so (PC in the trace), REF = sibling-chip
 * reference (i.MX ChipIdea RM / Linux udc.c / LK hsusb.c), INF = INFERRED. */
#include "ci_udc_core.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define CMD_RS    (1u << 0)
#define CMD_ATDTW (1u << 14)        /* HRD USB4 USBCMD: append semaphore */
#define CMD_SUTW  (1u << 13)        /* setup tripwire (EX 0x40d8, REF) */
#define CMD_ITC   (0xffu << 16)
#define CMD_SVC   (1u << 25)        /* MSM SESS_VLD_CTRL (EX 0x550c, REF LK) */
#define CMD_PHY_SUSP (3u << 29)     /* HRD p7627: ULPI_STP_CTRL | ASYNC_INTR_CTRL (EX devcfg_usb_asic_AF.so 0x1480/0x18f8) */

#define STS_UI    (1u << 0)
#define STS_PCI   (1u << 2)
#define STS_URI   (1u << 6)
#define STS_SLI   (1u << 8)
#define STS_HCH   (1u << 12)
#define STS_NAKI  (1u << 16)        /* HRD USB4 USBSTS bit16: RO, set when ENDPTNAK & ENDPTNAKEN */
#define INTR_NAKE (1u << 16)        /* HRD USB4 USBINTR bit16: NAK interrupt enable */
#define INTR_OK   (0x157u | INTR_NAKE) /* UE UEE PCE SEE URE SLE (EX 0x1dc4) + NAKE (HRD p7974) */

#define PSC_CCS   (1u << 0)
#define PSC_SUSP  (1u << 7)
#define PSC_PR    (1u << 8)
#define PSC_PFSC  (1u << 24)
/* FPR PP PO PIC PTC WKxx PHCD bit25 PTW STS: none written by ci.so */
#define PSC_BAD   0x32fff040u

#define OTG_IE_OK 0x1b000000u       /* IDIE AVVIE BSVIE BSEIE (EX 0x1dd0) */

#define TD_ACTIVE (1u << 7)
#define TD_IOC    (1u << 15)
#define QH_IOS    (1u << 15)
#define QH_ZLT    (1u << 29)

static bool fail(CiUdc *u, int reg, bool w, uint32_t v, const char *fmt, ...)
{
    char why[200];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(why, sizeof(why), fmt, ap);
    va_end(ap);
    if (!u->failed) {
        u->failed = true;
        u->ops->fault(u->ops->opaque, reg, w, v, why);
    }
    return false;
}

static int den(const CiUdc *u)
{
    return u->dccparams & 0x1f;
}

static uint32_t ep_mask(const CiUdc *u)
{
    return ((1u << den(u)) - 1) * 0x10001u;
}

static uint32_t bit_of(int idx)
{
    return 1u << ((idx & 1) * 16 + idx / 2);
}

static uint32_t qh(const CiUdc *u, int idx)
{
    return u->eplist + (uint32_t)idx * 64;
}

static bool owned(const CiUdc *u, uint64_t lifetime)
{
    return u->lifetime == lifetime && !u->lifetime_exhausted && !u->failed;
}

static bool invalidate(CiUdc *u)
{
    if (u->lifetime_exhausted || u->lifetime == UINT64_MAX) {
        u->lifetime_exhausted = true;
        return fail(u, -1, false, 0, "UDC lifetime exhausted; cancellation identity unknown");
    }
    u->lifetime++;
    return true;
}

static bool irq_update(CiUdc *u)
{
    uint64_t lifetime = u->lifetime;
    if (u->endptnak & u->endptnaken) {
        u->usbsts |= STS_NAKI;
    } else {
        u->usbsts &= ~STS_NAKI;
    }
    u->ops->irq(u->ops->opaque, (u->usbsts & u->usbintr & INTR_OK) ||
                ((u->otgsc >> 16) & (u->otgsc >> 24) & 0x7f));
    return owned(u, lifetime);
}

/* A callback can perform real self-MMIO reset/flush. Keep already completed
 * bus effects, but never publish the old result into replacement state. */
static bool dma_read(CiUdc *u, uint32_t pa, void *buf, uint32_t len, const char *why)
{
    uint64_t lifetime = u->lifetime;
    bool ok = u->ops->dma_read(u->ops->opaque, pa, buf, len);
    if (!owned(u, lifetime)) { return false; }
    return ok || fail(u, -1, false, pa, "%s", why);
}

static bool dma_write(CiUdc *u, uint32_t pa, const void *buf, uint32_t len, const char *why)
{
    uint64_t lifetime = u->lifetime;
    bool ok = u->ops->dma_write(u->ops->opaque, pa, buf, len);
    if (!owned(u, lifetime)) { return false; }
    return ok || fail(u, -1, true, pa, "%s", why);
}

static uint32_t le32(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

static bool rd32(CiUdc *u, uint32_t pa, uint32_t *v)
{
    uint8_t b[4];

    if (!dma_read(u, pa, b, 4, "DMA read error on the dQH list")) {
        return false;
    }
    *v = le32(b);
    return true;
}

static bool wr32(CiUdc *u, uint32_t pa, uint32_t v)
{
    uint8_t b[4];

    put32(b, v);
    return dma_write(u, pa, b, 4, "DMA write error on dQH/dTD");
}

bool ci_udc_connected(const CiUdc *u)
{
    /* pull-up on (RS) with software session valid; a host on the line */
    return u->peer && (u->usbcmd & CMD_RS) && u->sess_vld_en && (u->usbcmd & CMD_SVC);
}

typedef struct CiAddressAck {
    uint64_t lifetime, revision;
} CiAddressAck;

static bool address_order(CiUdc *, const CiAddressAck *);

/* Fetch a dTD into the dQH overlay (REF: current dTD pointer +0x04, dTD words
 * at +0x08..+0x20).  An inactive dTD leaves the endpoint idle (INF). */
static bool load_dtd(CiUdc *u, int idx, uint32_t pa, const CiAddressAck *ack)
{
    CiUdcEp *e = &u->ep[idx];
    uint8_t b[32];

    e->dtd = 0;
    if (pa & 0x1f) {
        return fail(u, -1, false, pa, "dTD pointer not 32-byte aligned");
    }
    if (!dma_read(u, pa, b + 4, 28, "DMA read error on a dTD") ||
        (ack && !address_order(u, ack))) {
        return false;
    }
    e->next = le32(b + 4);
    e->token = le32(b + 8);
    for (int k = 0; k < 5; k++) {
        e->page[k] = le32(b + 12 + 4 * k);
    }
    if (!(e->token & TD_ACTIVE)) {
        return true;
    }
    e->dtd = pa;
    e->total = (e->token >> 16) & 0x7fff;
    e->zlp_pending = false;
    put32(b, pa);
    return dma_write(u, qh(u, idx) + 4, b, 32, "DMA write error on the dQH overlay");
}

static void prime(CiUdc *u, uint32_t bits)
{
    if (!bits) { return; }
    if (!u->diagnostic_atomic_dma) {
        fail(u, 0x1b0, true, bits, "native dTD prime timing/clock/arbitration unmodeled; no immediate DMA or ready");
        return;
    }
    if (!invalidate(u)) { return; }
    for (int idx = 0; idx < 2 * den(u) && !u->failed; idx++) {
        CiUdcEp *e = &u->ep[idx];
        uint32_t bit = bit_of(idx), cap, next;
        int n = idx / 2, in = idx & 1;

        if (!(bits & bit)) {
            continue;
        }
        if (u->stat & bit) {
            fail(u, 0x1b0, true, bits, "prime of an endpoint that is still primed "
                 "(add-dTD tripwire path) not modelled");
            return;
        }
        if (n == 0 && (u->setupstat & 1)) {
            fail(u, 0x1b0, true, bits, "EP0 prime while ENDPTSETUPSTAT[0] is set: "
                 "controller behaviour UNKNOWN");
            return;
        }
        if (n && !(u->epctrl[n] & (in ? 0x800000u : 0x80u))) {
            fail(u, 0x1b0, true, bits, "prime of disabled endpoint %d %s", n, in ? "IN" : "OUT");
            return;
        }
        if (((u->epctrl[n] >> (in ? 18 : 2)) & 3) == 1) {
            fail(u, 0x1b0, true, bits, "isochronous endpoint %d not modelled", n);
            return;
        }
        if (!u->eplist) {
            fail(u, 0x1b0, true, bits, "ENDPOINTLISTADDR not programmed");
            return;
        }
        if (!rd32(u, qh(u, idx), &cap) || !rd32(u, qh(u, idx) + 8, &next)) {
            return;
        }
        if (cap >> 30) {
            fail(u, -1, false, qh(u, idx), "dQH MULT != 0 (isochronous) not modelled");
            return;
        }
        e->maxpkt = (cap >> 16) & 0x7ff;
        e->zlt = cap & QH_ZLT;
        if (next & 1) {
            continue;               /* empty list: nothing to prime (REF) */
        }
        if (!load_dtd(u, idx, next, NULL)) {
            return;
        }
        if (!e->dtd) {
            fail(u, -1, false, next, "prime of an inactive dTD not modelled");
            return;
        }
        u->stat |= bit;
    }
}


static void address_cancel(CiUdc *u)
{
    u->staged = false;
    u->deviceaddr = (uint32_t)u->addr << 25;
}

/* An actual ACK boundary of this explicit atomic packet contract, before
 * completion IRQ software runs. DMA callback writes to DEVICEADDR create
 * unproved ordering: preserve their effects but never consume their stage.
 * Global lifetime also matters because reset restarts address_revision. */
static bool address_order(CiUdc *u, const CiAddressAck *ack)
{
    if (!owned(u, ack->lifetime)) { return false; }
    return u->address_revision == ack->revision ||
           fail(u, 0x154, false, u->deviceaddr,
                "DEVICEADDR changed during packet DMA; ACK/SETUP ordering UNKNOWN");
}

static bool packet_complete(CiUdc *u, const CiAddressAck *ack, bool irq)
{
    if (ack) {
        if (!address_order(u, ack)) { return false; }
        if (u->staged) {
            u->addr = u->staged_addr;
            address_cancel(u); /* HRD p7978: EP0 IN ACK commits and clears */
        }
    }
    return !irq || irq_update(u);
}

/* dTD done: write back token, IOC -> ENDPTCOMPLETE + UI, follow next (REF). */
static bool retire(CiUdc *u, int idx, uint32_t remaining, const CiAddressAck *ack)
{
    CiUdcEp *e = &u->ep[idx];
    uint32_t q = qh(u, idx), done = e->dtd, next;

    /* UM10315 8.11.3: software may append by modifying the tail link while
     * active. Re-examine that link before advancing, not the stale fetch copy.
     * Clearing ATDTW marks this atomic diagnostic re-prime hazard; it does not
     * establish the duration/phase of an APQ hardware hazard window. */
    u->usbcmd &= ~CMD_ATDTW;
    if (!rd32(u, done, &next) || (ack && !address_order(u, ack))) { return false; }
    if (next & 0x1e) {
        return fail(u, -1, false, done, "dTD next pointer reserved bits unsupported");
    }
    e->next = next;
    e->token = (e->token & ~(0x7fffu << 16) & ~TD_ACTIVE) | remaining << 16;
    if (!wr32(u, done + 4, e->token) || (ack && !address_order(u, ack)) ||
        !wr32(u, q + 12, e->token) || (ack && !address_order(u, ack)) ||
        !wr32(u, q + 8, e->next) || (ack && !address_order(u, ack))) {
        return false;
    }
    if (e->token & TD_IOC) {
        u->complete |= bit_of(idx);
        u->usbsts |= STS_UI;
    }
    e->dtd = 0;
    if (!(e->next & 1) && !load_dtd(u, idx, e->next, ack)) {
        return false;
    }
    if (!e->dtd) {
        u->stat &= ~bit_of(idx);    /* list exhausted: endpoint idles */
    }
    return packet_complete(u, ack, true);
}

static bool progress(CiUdc *u, int idx, uint32_t remaining, const CiAddressAck *ack)
{
    CiUdcEp *e = &u->ep[idx];

    e->token = (e->token & ~(0x7fffu << 16)) | remaining << 16;
    return wr32(u, qh(u, idx) + 12, e->token) && packet_complete(u, ack, false);
}

/* Buffer at byte pos of the current dTD: page0 carries the offset, pages
 * 1..4 are 4 KiB frames (EX: ci.so fills them at 0x3514..0x3548). */
static bool xfer(CiUdc *u, CiUdcEp *e, uint32_t pos, uint8_t *buf, uint32_t len, bool to_mem, const CiAddressAck *ack)
{
    while (len) {
        uint32_t off = (e->page[0] & 0xfff) + pos, pg = off >> 12;
        uint32_t chunk = 0x1000 - (off & 0xfff), pa;
        bool ok;

        if (pg > 4) {
            return fail(u, -1, to_mem, e->dtd, "transfer beyond the 5 dTD buffer pages");
        }
        pa = (e->page[pg] & ~0xfffu) | (off & 0xfff);
        chunk = chunk < len ? chunk : len;
        ok = to_mem ? dma_write(u, pa, buf, chunk, "DMA error on a dTD buffer")
                    : dma_read(u, pa, buf, chunk, "DMA error on a dTD buffer");
        if (!ok || (ack && !address_order(u, ack))) { return false; }
        pos += chunk;
        buf += chunk;
        len -= chunk;
    }
    return true;
}

/* Common checks of a host token; CI_ACK: the endpoint answers. */
static int target(CiUdc *u, uint8_t addr, uint8_t n, bool in)
{
    if (u->failed) {
        return CI_FAULT;
    }
    if (!ci_udc_connected(u) || u->in_reset || u->suspended || (u->addr && addr != u->addr)) {
        return CI_TIMEOUT;          /* no device answers on the bus */
    }
    if (n >= den(u)) {
        fail(u, -1, false, n, "token to endpoint %u the controller does not have: "
             "response UNKNOWN", n);
        return CI_FAULT;
    }
    if (n && !(u->epctrl[n] & (in ? 0x800000u : 0x80u))) {
        /* A disabled endpoint sends no handshake: the host sees a timeout
         * (the guest disables endpoints while it restarts the device stack). */
        return CI_TIMEOUT;
    }
    if (u->epctrl[n] & (in ? 0x10000u : 1u)) {
        return CI_STALL;
    }
    return u->stat & bit_of(2 * n + in) ? CI_ACK : CI_NAK;
}

static int peer_in(CiUdc *u, uint8_t addr, uint8_t n, uint8_t *buf, uint32_t max,
                   uint32_t *len)
{
    int idx = 2 * n + 1, r = target(u, addr, n, true);
    CiUdcEp *e;
    uint32_t rem, pkt = 0;
    CiAddressAck ack = { u->lifetime, u->address_revision };

    *len = 0;
    if (r == CI_NAK) {
        u->endptnak |= bit_of(idx);
        if ((u->endptnaken & bit_of(idx)) && !irq_update(u)) {
            return CI_FAULT;
        }
    }
    if (r != CI_ACK) {
        return r;
    }
    e = &u->ep[idx];
    rem = (e->token >> 16) & 0x7fff;
    if (!e->maxpkt) {
        fail(u, -1, false, qh(u, idx), "dQH max packet length 0");
        return CI_FAULT;
    }
    if (!e->zlp_pending) {
        pkt = rem < e->maxpkt ? rem : e->maxpkt;
        if (pkt > max) {
            fail(u, -1, false, e->dtd, "IN packet %u larger than the host buffer %u", pkt, max);
            return CI_FAULT;
        }
        if (!xfer(u, e, e->total - rem, buf, pkt, false, n == 0 ? &ack : NULL)) {
            return CI_FAULT;
        }
        rem -= pkt;
    }
    /* ZLT=0 (ci.so leaves it 0 on EP0, EX 0x28d8): a transfer ending on a
     * full packet is closed by a zero-length packet (REF RM dQH ZLT, INF) */
    if (!rem && pkt && pkt == e->maxpkt && !e->zlt) {
        e->zlp_pending = true;
        r = progress(u, idx, 0, n == 0 ? &ack : NULL) ? CI_ACK : CI_FAULT;
    } else if (!rem) {
        r = retire(u, idx, 0, n == 0 ? &ack : NULL) ? CI_ACK : CI_FAULT;
    } else {
        r = progress(u, idx, rem, n == 0 ? &ack : NULL) ? CI_ACK : CI_FAULT;
    }
    if (r == CI_ACK) { *len = pkt; }
    return r;
}

static int peer_out(CiUdc *u, uint8_t addr, uint8_t n, const uint8_t *buf, uint32_t len)
{
    int idx = 2 * n, r = target(u, addr, n, false);
    CiUdcEp *e;
    uint32_t rem;

    /* target's ACK/NAK/STALL all identify an addressed host token.
     * HRD p7978 says OUT occurs, unlike IN's explicit ACK qualifier. */
    if (n == 0 && (r == CI_ACK || r == CI_NAK || r == CI_STALL)) {
        address_cancel(u);
    }
    if (r == CI_NAK) {
        u->endptnak |= bit_of(idx);
        if ((u->endptnaken & bit_of(idx)) && !irq_update(u)) {
            return CI_FAULT;
        }
    }
    if (r != CI_ACK) {
        return r;
    }
    e = &u->ep[idx];
    rem = (e->token >> 16) & 0x7fff;
    if (!e->maxpkt || len > e->maxpkt) {
        fail(u, -1, true, qh(u, idx), "OUT packet %u above max packet %u", len, e->maxpkt);
        return CI_FAULT;
    }
    if (len > rem) {
        fail(u, -1, true, e->dtd, "OUT data beyond the dTD length: controller status UNKNOWN");
        return CI_FAULT;
    }
    /* ponytail: const dropped for the shared copy loop, buf is only read */
    if (!xfer(u, e, e->total - rem, (uint8_t *)(uintptr_t)buf, len, true, NULL)) {
        return CI_FAULT;
    }
    rem -= len;
    if (rem && len == e->maxpkt) {
        return progress(u, idx, rem, NULL) ? CI_ACK : CI_FAULT;
    }
    /* UM10315 8.7: an actual short RX packet completes this dTD successfully
     * with residual bytes, independently of IOC. Next describes the next
     * queued dTD, not an inferred USB/application request boundary. retire()
     * follows that actual link; IOC only qualifies completion notification
     * (APQ8064 HRD8006), never permission to retire the received packet. */
    return retire(u, idx, rem, NULL) ? CI_ACK : CI_FAULT;
}

/* Packet APIs are synchronous. Track only their call scope so a reentrant
 * SETUP cannot silently replay a committed non-control DMA prefix. Queue state
 * of independent endpoints is not affected by an ordinary new SETUP. */
int ci_udc_peer_in(CiUdc *u, uint8_t addr, uint8_t n, uint8_t *buf, uint32_t max,
                   uint32_t *len)
{
    uint32_t previous = u->packet_calls;
    uint32_t bit = n < CI_UDC_MAX_EP ? bit_of(2 * n + 1) : 0;
    uint64_t life = u->lifetime;
    u->packet_calls |= bit;
    int result = peer_in(u, addr, n, buf, max, len);
    if (u->lifetime == life) { u->packet_calls = previous; }
    else { u->packet_calls &= ~bit; }
    return result;
}

int ci_udc_peer_out(CiUdc *u, uint8_t addr, uint8_t n, const uint8_t *buf, uint32_t len)
{
    uint32_t previous = u->packet_calls;
    uint32_t bit = n < CI_UDC_MAX_EP ? bit_of(2 * n) : 0;
    uint64_t life = u->lifetime;
    u->packet_calls |= bit;
    int result = peer_out(u, addr, n, buf, len);
    if (u->lifetime == life) { u->packet_calls = previous; }
    else { u->packet_calls &= ~bit; }
    return result;
}

int ci_udc_peer_setup(CiUdc *u, uint8_t addr, const uint8_t setup[8])
{
    uint32_t cap;
    CiAddressAck episode;

    if (u->failed) {
        return CI_FAULT;
    }
    if (!ci_udc_connected(u) || u->in_reset || u->suspended || (u->addr && addr != u->addr)) {
        return CI_TIMEOUT;
    }
    if (!u->slom) {
        fail(u, -1, true, 0, "SETUP with USBMODE.SLOM=0 (setup lockout) not modelled");
        return CI_FAULT;
    }
    if (!u->eplist) {
        fail(u, -1, true, 0, "SETUP before ENDPOINTLISTADDR was programmed");
        return CI_FAULT;
    }
    if (!u->diagnostic_atomic_dma) {
        fail(u, -1, true, qh(u, 0) + 0x28, "native SETUP DMA timing/clock/arbitration unmodeled");
        return CI_FAULT;
    }
    if (u->packet_calls & ~0x10001u) {
        fail(u, -1, true, u->packet_calls,
             "SETUP during non-EP0 packet callback: serial/DMA ordering UNKNOWN");
        return CI_FAULT;
    }
    /* UM10315 8.8.2/8.8.3: a new SETUP clears readiness for the previous
     * control data/status phase. Cancel both EP0 directions, not other pipes.
     * This is the existing atomic profile: no physical flush latency is claimed.
     * Invalidate even when idle so a SETUP received from a DMA callback cancels
     * an older SETUP/packet before it can publish into this new episode.
     * Already committed RAM effects remain; no old dTD completion is invented. */
    if (!invalidate(u)) { return CI_FAULT; }
    u->stat &= ~0x10001u;
    for (unsigned idx = 0; idx < 2; idx++) {
        u->ep[idx].dtd = 0;
        u->ep[idx].zlp_pending = false;
    }
    episode = (CiAddressAck){ u->lifetime, u->address_revision };
    if (!rd32(u, qh(u, 0), &cap) || !address_order(u, &episode)) {
        return CI_FAULT;
    }
    if (!dma_write(u, qh(u, 0) + 0x28, setup, 8, "DMA write error on the setup buffer")) {
        return CI_FAULT;
    }
    if (!address_order(u, &episode)) { return CI_FAULT; }
    address_cancel(u); /* qualified SETUP receipt, before completion IRQ */
    u->epctrl[0] &= ~0x10001u;      /* REF RM ENDPTCTRL0: SETUP clears EP0 stall */
    u->usbcmd &= ~CMD_SUTW;         /* REF tripwire */
    u->setupstat |= 1;
    if (cap & QH_IOS) {
        u->usbsts |= STS_UI;
    }
    return irq_update(u) ? CI_ACK : CI_FAULT;
}

int ci_udc_peer_attach(CiUdc *u, bool hs)
{
    if (u->failed || u->peer) {
        return CI_FAULT;
    }
    u->peer = true;
    u->peer_hs = hs;
    return CI_ACK;
}

int ci_udc_peer_detach(CiUdc *u)
{
    if (u->failed || !u->peer) {
        return CI_FAULT;
    }
    if (ci_udc_connected(u) && !u->suspended) {
        /* session stays valid by software: the device only sees an idle bus
         * (USB 2.0 7.1.7.6 suspend; REF SLI) */
        u->suspended = true;
        u->usbsts |= STS_SLI;
    }
    u->peer = false;
    irq_update(u);
    return CI_ACK;
}

int ci_udc_peer_reset(CiUdc *u, bool begin)
{
    if (u->failed) {
        return CI_FAULT;
    }
    if (!ci_udc_connected(u) || begin == u->in_reset) {
        return CI_TIMEOUT;
    }
    if (begin && !invalidate(u)) { return CI_FAULT; }
    u->in_reset = begin;
    if (begin) {
        /* HRD USB4 ENDPTSTAT p8005 / §23.6.3.2: a USB reset clears buffer ready and NAK status.
         * Cancel working ownership without writing any dTD or buffer RAM. */
        u->stat = 0;
        u->endptnak = 0;
        for (unsigned i = 0; i < 2 * CI_UDC_MAX_EP; i++) {
            u->ep[i].dtd = 0;
            u->ep[i].zlp_pending = false;
        }
        /* REF RM bus reset: address back to 0, USBSTS.URI, PORTSC.PR */
        u->suspended = u->hs = u->staged = false;
        u->addr = 0;
        u->deviceaddr = 0;
        u->address_revision = 0;
        u->usbsts |= STS_URI;
    } else {
        /* REF RM: PCI when the port enters FS/HS operation after reset */
        u->hs = u->peer_hs && !u->pfsc;
        u->usbsts |= STS_PCI;
    }
    irq_update(u);
    return CI_ACK;
}

int ci_udc_peer_suspend(CiUdc *u, bool suspend)
{
    if (u->failed) {
        return CI_FAULT;
    }
    if (!ci_udc_connected(u) || u->in_reset || suspend == u->suspended) {
        return CI_TIMEOUT;
    }
    u->suspended = suspend;
    u->usbsts |= suspend ? STS_SLI : STS_PCI;   /* REF: PCI on resume */
    irq_update(u);
    return CI_ACK;
}

void ci_udc_init(CiUdc *u, const CiUdcOps *ops, uint32_t dccparams, uint32_t otgsc_por)
{
    memset(u, 0, sizeof(*u));
    u->ops = ops;
    u->dccparams = dccparams;
    u->otgsc_por = otgsc_por;
    ci_udc_reset(u);
}

static void reset(CiUdc *u, bool power_on)
{
    if (!invalidate(u)) { return; }
    /* the line (peer) and the MSM glue bit survive a controller reset */
    u->usbcmd = u->usbsts = u->usbintr = u->deviceaddr = u->eplist = u->pfsc = 0;
    u->endptnak = u->endptnaken = 0;
    u->setupstat = u->stat = u->complete = 0;
    memset(u->epctrl, 0, sizeof(u->epctrl));
    memset(u->ep, 0, sizeof(u->ep));
    /* REF: NXP UM10315 Ch8 3.1 p114, common ChipIdea reset domain.
     * Keep pending OTG status and its IRQ uninterrupted on USBCMD.RESET. */
    if (power_on) {
        u->otgsc = u->otgsc_por;
    }
    u->addr = u->staged_addr = 0;
    u->address_revision = 0;
    u->staged = u->in_reset = u->suspended = u->hs = u->slom = false;
    u->packet_calls = 0;
    irq_update(u);
}

void ci_udc_reset(CiUdc *u)
{
    reset(u, true);
}

void ci_udc_soft_reset(CiUdc *u)
{
    reset(u, false);
}

bool ci_udc_caps_valid(uint32_t caps)
{
    uint32_t n = caps & 0x1f;

    return !(caps & ~(CI_DCC_HC | CI_DCC_DC | 0x1fu)) &&
           n <= CI_UDC_MAX_EP && ((caps & CI_DCC_DC) || !n);
}

bool ci_udc_enter(CiUdc *u, uint32_t usbcmd, bool slom)
{
    if (u->failed) {
        return false;
    }
    if (!ci_udc_caps_valid(u->dccparams) ||
        !(u->dccparams & CI_DCC_DC) || !den(u)) {
        return fail(u, 0x1a8, true, slom ? 0x1a : 2,
                    "device mode requires DCCPARAMS.DC and DEN in 1..16");
    }
    u->usbcmd = usbcmd;
    u->slom = slom;
    return true;
}

bool ci_udc_owns(uint32_t off)
{
    switch (off) {
    case 0x140: case 0x144: case 0x148: case 0x154: case 0x158: case 0x178:
    case 0x17c: case 0x184: case 0x1a4: case 0x1ac: case 0x1b0: case 0x1b4:
    case 0x1b8: case 0x1bc:
        return true;
    }
    return off >= 0x1c0 && off < 0x200 && !(off & 3);
}

uint32_t ci_udc_read(CiUdc *u, uint32_t off)
{
    uint32_t v;

    switch (off) {
    case 0x140:
        return u->usbcmd;
    case 0x144:
        return u->usbsts | (u->usbcmd & CMD_RS ? 0 : STS_HCH);
    case 0x148:
        return u->usbintr;
    case 0x154:
        /* Upper seven bits are ACTIVE device address; new USBADR is hidden
         * while USBADRA is armed. Reserved low-bit zero policy unchanged. */
        return (uint32_t)u->addr << 25 | (u->staged ? 1u << 24 : 0);
    case 0x158:
        return u->eplist;
    case 0x178:
        return u->endptnak;
    case 0x17c:
        return u->endptnaken;
    case 0x184:                     /* PTS 31:30 is added by the wrapper */
        v = u->pfsc;
        if (ci_udc_connected(u)) {
            v |= u->in_reset ? PSC_PR : PSC_CCS;
            v |= u->suspended ? PSC_SUSP : 0;
            v |= u->hs && !u->in_reset ? 2u << 26 : 0;
        }
        return v;
    case 0x1a4:
        return u->otgsc;
    case 0x1ac:
        return u->setupstat;
    case 0x1b0: case 0x1b4:
        return 0;                   /* prime/flush complete synchronously */
    case 0x1b8:
        return u->stat;
    case 0x1bc:
        return u->complete;
    }
    if ((int)(off - 0x1c0) / 4 >= den(u)) {
        fail(u, off, false, 0, "ENDPTCTRL of an endpoint beyond DCCPARAMS.DEN");
        return 0;
    }
    return off == 0x1c0 ? 0x00800080u | u->epctrl[0] : u->epctrl[(off - 0x1c0) / 4];
}

static void usbcmd_write(CiUdc *u, uint32_t val)
{
    bool rise = (val & CMD_RS) && !(u->usbcmd & CMD_RS), was = ci_udc_connected(u);

    if (val & ~(CMD_RS | CMD_SUTW | CMD_ATDTW | CMD_ITC | CMD_SVC | CMD_PHY_SUSP)) {
        fail(u, 0x140, true, val, "USBCMD bits not modelled in device mode");
        return;
    }
    if ((val & CMD_RS) && (val & CMD_ITC)) {
        fail(u, 0x140, true, val, "device run with USBCMD.ITC != 0: interrupt threshold "
             "not modelled");
        return;
    }
    if ((val & CMD_RS) && !(u->sess_vld_en && (val & CMD_SVC))) {
        fail(u, 0x140, true, val, "device run without software session valid "
             "(GENCONFIG_2 bit7 + USBCMD bit25): VBUS/session input of this port not "
             "modelled");
        return;
    }
    u->usbcmd = val;
    if (was && !ci_udc_connected(u)) {
        u->in_reset = u->suspended = u->hs = false;     /* pull-up removed */
    }
    if (rise && !u->peer) {
        u->ops->note(u->ops->opaque, "device pull-up on with session valid, but no USB "
                     "host is modelled on this port: waiting, no bus reset will come");
    }
}

void ci_udc_write(CiUdc *u, uint32_t off, uint32_t val)
{
    int n;

    if (u->failed) {
        return;
    }
    switch (off) {
    case 0x140:
        usbcmd_write(u, val);
        return;
    case 0x144:
        u->usbsts &= ~(val & 0x1ffu);
        break;
    case 0x148:
        if (val & ~INTR_OK) {
            fail(u, off, true, val, "USBINTR bits beyond ci.so's 0x157 not modelled");
            return;
        }
        u->usbintr = val;
        break;
    case 0x154:
        if (val & 0x00ffffffu) {
            fail(u, off, true, val, "DEVICEADDR reserved bits");
            return;
        }
        if (u->address_revision == UINT64_MAX) {
            fail(u, off, true, val, "DEVICEADDR write episode exhausted");
            return;
        }
        ++u->address_revision;
        if (val & (1u << 24)) {
            u->staged = true;
            u->staged_addr = val >> 25;
        } else {
            u->staged = false;
            u->addr = val >> 25;
        }
        u->deviceaddr = (uint32_t)u->addr << 25 | (u->staged ? 1u << 24 : 0);
        return;
    case 0x158:
        /* APQ8064 HRD USB4 p7979: bits10:0 have no effect and read zero.
         * Compare the effective base: ignored bits must not cancel DMA. */
        if ((val & ~0x7ffu) == u->eplist) { return; }
        /* No sourced active-list relocation/cache ownership contract. Keeping
         * cached old dTDs while qh() uses a new base corrupts the new list.
         * Refuse before changing either authority; do not invent a flush. */
        if (u->stat) {
            fail(u, off, true, val,
                 "ENDPOINTLISTADDR relocation with active endpoints: ownership UNKNOWN");
            return;
        }
        if (!invalidate(u)) { return; }
        u->eplist = val & ~0x7ffu;
        return;
    case 0x178:
        if (val & ~ep_mask(u)) {
            fail(u, off, true, val, "ENDPTNAK bit beyond DCCPARAMS.DEN");
            return;
        }
        u->endptnak &= ~(val & ep_mask(u));
        break;
    case 0x17c:
        if (val & ~ep_mask(u)) {
            fail(u, off, true, val, "ENDPTNAKEN bit beyond DCCPARAMS.DEN");
            return;
        }
        u->endptnaken = val & ep_mask(u);
        break;
    case 0x184:
        if (val & PSC_BAD) {
            fail(u, off, true, val, "PORTSC device-mode bits (test mode, PHCD, FPR, "
                 "indicators, wake) not modelled");
            return;
        }
        u->pfsc = val & PSC_PFSC;
        return;
    case 0x1a4:
        if ((val ^ u->otgsc) & 0xff) {
            fail(u, off, true, val, "OTGSC control bits change not evidenced");
            return;
        }
        if (val & 0x80800000u || (val & 0x7f000000u & ~OTG_IE_OK)) {
            fail(u, off, true, val, "OTGSC interrupt enables beyond ci.so's 0x1b000000");
            return;
        }
        u->otgsc = ((u->otgsc & ~0x7f000000u) | (val & 0x7f000000u)) & ~(val & 0x7f0000u);
        break;
    case 0x1ac:
        u->setupstat &= ~(val & 0xffffu);
        return;
    case 0x1b0:
        if (val & ~ep_mask(u)) {
            fail(u, off, true, val, "ENDPTPRIME bit beyond DCCPARAMS.DEN");
            return;
        }
        prime(u, val);
        return;
    case 0x1b4:
        if ((val & ep_mask(u)) && !u->diagnostic_atomic_dma) {
            fail(u, off, true, val, "native dTD flush timing/clock/arbitration unmodeled; no immediate completion");
            return;
        }
        if ((val & ep_mask(u)) && !invalidate(u)) { return; }
        val &= ep_mask(u);          /* unimplemented endpoint bits ignored (REF) */
        u->stat &= ~val;
        for (n = 0; n < 2 * CI_UDC_MAX_EP; n++) {
            if (val & bit_of(n)) {
                u->ep[n].dtd = 0;
                u->ep[n].zlp_pending = false;
            }
        }
        return;
    case 0x1b8:
        fail(u, off, true, val, "ENDPTSTAT is read-only");
        return;
    case 0x1bc:
        u->complete &= ~val;
        break;
    default:
        n = (int)(off - 0x1c0) / 4;
        if (n >= den(u)) {
            fail(u, off, true, val, "ENDPTCTRL of an endpoint beyond DCCPARAMS.DEN");
        } else if (n == 0) {
            u->epctrl[0] = val & 0x10001u;  /* EP0 is fixed control, always on (REF) */
        } else if (val & ~0x00cd00cdu) {
            fail(u, off, true, val, "ENDPTCTRL data source/sink, toggle inhibit or "
                 "reserved bits not modelled");
        } else {
            /* ponytail: TXR/RXR self-clear; data toggles not tracked, the test
             * host never retries.  Track them when a lossy host is modelled. */
            u->epctrl[n] = val & ~0x00400040u;
        }
        return;
    }
    irq_update(u);
}
