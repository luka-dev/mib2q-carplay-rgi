/* SPDX-License-Identifier: GPL-2.0-or-later
 * W12 standalone ChipIdea device-controller core (no QEMU headers): the
 * device-mode register file of the APQ8064 HSUSB block and a diagnostic dQH/dTD engine
 * (DMA through callbacks, one level IRQ).
 *
 * Driven by the factory devu-usbrndis-msm8960-ci.so (sha b3811ff5...); every
 * register access it makes is listed with its PC in
 * evidence/work-packages/W12/hsusb-register-trace.json (EXTRACTED).  Data
 * structure layout is EXTRACTED from that driver: dQH list 2 KiB aligned,
 * dQH (2*ep + dir) * 64, capabilities word +0x00 (IOS bit15 on EP0, ZLT bit29
 * on the others, max packet 26:16), overlay next +0x08 / token +0x0c / pages
 * +0x10..+0x20, setup buffer +0x28; dTD 32 B: next, token (total 30:16, IOC
 * bit15, active bit7), 5 page pointers.
 * Hardware semantics the driver relies on are REFERENCE (sibling chips: public
 * Freescale/NXP i.MX ChipIdea "USB-OTG" reference-manual chapters; Linux
 * drivers/usb/chipidea/udc.c and LK platform/msm_shared/hsusb.c, cited, not
 * imported).  Behaviour neither evidenced nor referenced fails visibly.
 *
 * Native prime/flush/SETUP DMA refuse before effects: actual clock/arbiter
 * timing is unresolved (HRD explicitly requires traffic-dependent prime delay).
 * diagnostic_atomic_dma must be selected explicitly by the embedding to use
 * the legacy untimed transaction model; it is not native timing or board proof.
 * Within that profile, an actual short OUT completes the current dTD with its
 * residual count and follows Next independently of IOC. IOC controls only
 * notification; no application request boundary or missing ZLP is invented.
 * ENDPOINTLISTADDR ignores bits10:0 (HRD USB4 p7979). Relocating the base
 * with active endpoints refuses visibly: cache/queue ownership is unknown.
 * New qualified SETUP cancels prior EP0 readiness in both directions and
 * delivers its actual setup bytes; old dTD tokens/other endpoints are preserved.
 * This remains an atomic reference-IP behavior, not native flush timing.
 *
 * The far side of the port (a USB host) is not board hardware known for any
 * instance; the ci_udc_peer_* calls exist for an explicit test-only host. */
#ifndef MHI2Q_W12_CI_UDC_CORE_H
#define MHI2Q_W12_CI_UDC_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CI_UDC_MAX_EP 16
#define CI_DCC_DC (1u << 7)
#define CI_DCC_HC (1u << 8)

/* host-side transaction results */
enum { CI_ACK = 0, CI_NAK = 1, CI_STALL = 2, CI_TIMEOUT = 3, CI_FAULT = 4 };

typedef struct CiUdcOps {
    void *opaque;
    bool (*dma_read)(void *opaque, uint32_t pa, void *buf, uint32_t len);
    bool (*dma_write)(void *opaque, uint32_t pa, const void *buf, uint32_t len);
    void (*irq)(void *opaque, bool level);
    /* visible stop: reg = register offset, or -1 with val = DMA address */
    void (*fault)(void *opaque, int reg, bool write, uint32_t val, const char *why);
    void (*note)(void *opaque, const char *msg);     /* log line, no stop */
} CiUdcOps;

typedef struct CiUdcEp {            /* index 2 * ep + dir (dir 1 = IN) */
    uint32_t dtd;                   /* PA of the dTD in the overlay, 0: idle */
    uint32_t next, token, page[5];  /* overlay working copy */
    uint32_t total, maxpkt;
    bool zlt;                       /* dQH bit29: no automatic ZLP */
    bool zlp_pending;
} CiUdcEp;

typedef struct CiUdc {
    const CiUdcOps *ops;
    uint32_t dccparams;             /* DEN = bits 4:0 */
    uint32_t otgsc_por;             /* OTGSC after reset (control + line bits) */
    uint64_t address_revision;      /* nonwrapping DEVICEADDR write episode */
    uint64_t lifetime;              /* reset/queue cancellation, never wraps */
    bool lifetime_exhausted;
    bool diagnostic_atomic_dma;    /* explicit untimed legacy component only */
    bool slom;                      /* USBMODE.SLOM of the device-mode entry */
    bool sess_vld_en;               /* GENCONFIG_2 bit7 (MSM glue, wrapper) */
    uint32_t usbcmd, usbsts, usbintr, deviceaddr, eplist, pfsc, otgsc;
    uint32_t endptnak, endptnaken;
    uint32_t setupstat, stat, complete, epctrl[CI_UDC_MAX_EP];
    uint32_t packet_calls;           /* transient synchronous peer-call scope, not migration state */
    uint8_t addr, staged_addr;
    bool staged;
    bool peer, peer_hs, in_reset, suspended, hs, failed;
    CiUdcEp ep[2 * CI_UDC_MAX_EP];
} CiUdc;

/* init requires fresh storage; use reset on an existing controller. */
void ci_udc_init(CiUdc *u, const CiUdcOps *ops, uint32_t dccparams, uint32_t otgsc_por);
void ci_udc_reset(CiUdc *u);        /* power-on/system reset: explicit OTGSC POR */
void ci_udc_soft_reset(CiUdc *u);   /* USBCMD.RST: all OTGSC bits retained */
/* APQ8064 HRD Rev.C pp.7962-7963: reserved bits zero, DEN 0..16;
 * a non-device-capable controller has DEN=0. Zero is valid but cannot run UDC. */
bool ci_udc_caps_valid(uint32_t dccparams);
/* USBMODE.CM = device: USBCMD is one physical register, take its value */
bool ci_udc_enter(CiUdc *u, uint32_t usbcmd, bool slom);
bool ci_udc_owns(uint32_t off);     /* device-mode offsets handled here */
uint32_t ci_udc_read(CiUdc *u, uint32_t off);
void ci_udc_write(CiUdc *u, uint32_t off, uint32_t val);
bool ci_udc_connected(const CiUdc *u);

/* Test-only RAW host tokens on the far side (not address-filtered above
 * this controller): documented USBADR0 matches every incoming address;
 * a nonzero active address matches exactly. No generic USB peer change. */
int ci_udc_peer_attach(CiUdc *u, bool hs);
int ci_udc_peer_detach(CiUdc *u);
int ci_udc_peer_reset(CiUdc *u, bool begin);
int ci_udc_peer_suspend(CiUdc *u, bool suspend);
int ci_udc_peer_setup(CiUdc *u, uint8_t addr, const uint8_t setup[8]);
int ci_udc_peer_in(CiUdc *u, uint8_t addr, uint8_t ep, uint8_t *buf, uint32_t max,
                   uint32_t *len);
int ci_udc_peer_out(CiUdc *u, uint8_t addr, uint8_t ep, const uint8_t *buf, uint32_t len);

#endif
