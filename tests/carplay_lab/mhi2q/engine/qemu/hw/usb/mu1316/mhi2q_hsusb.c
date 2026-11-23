/* SPDX-License-Identifier: GPL-2.0-or-later
 * MHI2Q W12: APQ8064 HSUSB controller (ChipIdea core + MSM glue), host and device mode.
 *
 * Register-compatible part (EHCI 1.0 capability/operational registers and the
 * standard PORTSC bits) is executed by QEMU's EHCI core (hw/usb/hcd-ehci.c,
 * schedules, DMA, IRQ).  Everything ChipIdea/MSM specific is native here and
 * every offset or value without evidence fails visibly with PA + guest PC.
 *
 * Evidence (factory devu-compiled-ehci-arc-msm8960.so sha f01161cb..., host
 * path, and devu-usbrndis-msm8960-ci.so sha b3811ff5..., device path; PCs in
 * evidence/work-packages/W12/hsusb-register-trace.json):
 *  - CAPLENGTH byte read at +0x100 (0x8930) locates the operational block;
 *    HCIVERSION halfword (0x8948) is read and discarded;
 *  - USBCMD |= HCRESET, poll bit1 (0x8678..0x86b8);
 *  - USBMODE RMW CM=3 then |= SDIS 0x10 (0x4d40..0x4d60);
 *  - PORTSC RMW PTS=10b ULPI (0x9910/0x991c); AHBBURST +0x90 = 0 (0x992c),
 *    AHBMODE +0x98 = 8 (0x993c) (names: Linux msm_hsusb_hw.h, REFERENCE);
 *  - HCSPARAMS N_PORTS/PPC, HCCPARAMS bits 0..2 consumed (0x2b18/0x2b98);
 *  - FRINDEX/PERIODICLISTBASE/ASYNCLISTADDR, USBINTR = 0x33, USBCMD RS,
 *    CONFIGFLAG = 1 (0x8b60..0x8bcc);
 *  - root port reset: PORTSC |= PR, delay 50 ms, poll until PR reads 0 with
 *    no software write (0x6c00..0x6c3c): ChipIdea clears PR itself;
 *  - speed from PORTSC PSPD bits 27:26 (0x2cd8).
 *  - device path (ci.so): ULPI viewport +0x170 RUN/RW/SYNC protocol, PHY
 *    registers 0x80..0x83 per instance and 0x96 <- 3, GENCONFIG +0x9c = 0xc90,
 *    GENCONFIG_2 +0xa0 RMW bit7, USBCMD bit25.
 *  - device mode (wave 6b): DCCPARAMS +0x124 read before anything else
 *    (0x26b0), ID/HWDEVICE +0x000/+0x00c only logged (0x2180/0x2188),
 *    USBMODE |= 0x1a (0x2234); the ChipIdea device controller (dQH/dTD,
 *    ENDPT*, DEVICEADDR, OTGSC) is the standalone core ci_udc_core.c, DMA on
 *    the SoC address space, IRQ ORed with the EHCI core's line.
 * Silicon values without fitted captures remain explicit properties without
 * defaults (hcsparams, hccparams, pts-por, usbmode-por, port-reset-ns,
 * dccparams, ci-id, ci-hwdevice, genconfig2-por, otgsc-por); the first guest
 * access that needs one fails visibly and names the property.
 * APQ8064 HRD Rev.C reference values/fields are pinned separately in
 * evidence/work-packages/W12/apq8064-usb-hrd-w7b.json (not installed-chip data).
 * x-test-host/x-test-op: explicit TEST-ONLY USB host on the far side of the
 * device port (no board fact says what is there); off unless set.
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/core/cpu.h"
#include "hw/usb/hcd-ehci.h"
#include "hw/usb/ehci-regs.h"
#include "sysemu/cpus.h"
#include "exec/memory.h"
#include "migration/vmstate.h"
#include "sysemu/runstate.h"
#include "sysemu/cpu-timers.h"
#include "exec/address-spaces.h"
#define TYPE_MHI2Q_HSUSB "mhi2q-hsusb"
#include "ci_udc_core.h"

OBJECT_DECLARE_SIMPLE_TYPE(Mhi2qHsusb, MHI2Q_HSUSB)

#define UNSET32 UINT32_MAX
#define UNSET64 UINT64_MAX

#define OP 0x140                     /* operational block (CAPLENGTH 0x40) */
#define PORTSC_EHCI 0x007fffff       /* bits QEMU's EHCI core owns */
#define PORTSC_PTC_PIC 0x000fc000
#define ULPI_WU   (1u << 31)
#define ULPI_RUN  (1u << 30)
#define ULPI_RW   (1u << 29)
#define ULPI_SS   (1u << 27)

struct Mhi2qHsusb {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    MemoryRegion dma_mr;
    AddressSpace dma_as;
    EHCIState ehci;
    QEMUTimer *pr_timer;
    QEMUBH *nodev_bh;
    /* icount only: drives hs_nodev_bh at a virtual-time point instead of a
     * main-loop BH (same reason as the W12 ehci-icount-async patch). */
    QEMUTimer *nodev_timer;

    /* properties */
    uint32_t base;                   /* physical base, for diagnostics */
    uint64_t hcsparams, hccparams;   /* UNSET64: not provided */
    uint32_t pts_por, usbmode_por;   /* UNSET32: not provided */
    uint64_t port_reset_ns;          /* 0: not provided */

    /* native state */
    uint32_t glue[4];                /* +0x90 +0x98 +0x9c +0xa0 */
    uint8_t glue_known;
    uint32_t usbmode;
    bool usbmode_known;
    uint32_t pts;
    bool pts_known;
    bool pr_pending;
    uint32_t viewport;
    uint8_t ulpi[256];
    uint8_t ulpi_known[32];
    bool failed;

    /* device mode (wave 6b) & PHY/ULPI properties */
    uint32_t dccparams, ci_id, ci_hwdevice, genconfig2_por, otgsc_por;
    uint32_t hs_phy_ctrl_por, ulpi_vendor_id, ulpi_product_id;
    uint32_t hs_phy_ctrl;
    bool hs_phy_ctrl_known;
    CiUdc udc;
    CiUdcOps udc_ops;
    qemu_irq irq_out;
    bool ehci_level, udc_level;
    bool diagnostic_atomic_udc;      /* incomplete untimed component profile */
    bool test_host;                  /* x-test-host: TEST ONLY peer enabled */
    char *test_reply;
};

uint64_t mhi2q_usb_current_pc(void)  /* also used by mc/W12 */
{
    CPUState *cs = current_cpu ? current_cpu : first_cpu;

    if (!cs) {
        return 0;
    }
    return (uint64_t)CPU_GET_CLASS(cs)->get_pc(cs);
}

static void hs_stop(Mhi2qHsusb *s, const char *kind, uint64_t addr, unsigned size,
                    uint64_t val, const char *msg)
{
    g_autofree char *path = NULL;

    if (s->failed) {
        return;
    }
    s->failed = true;
    path = object_get_canonical_path(OBJECT(s));
    error_report("MHI2Q_USB_UNMODELED %s addr=0x%08" PRIx64 " size=%u value=0x%"
                 PRIx64 " pc=0x%08" PRIx64 " dev=%s: %s",
                 kind, addr, size, val, mhi2q_usb_current_pc(), path, msg);
    qemu_system_shutdown_request_with_code(SHUTDOWN_CAUSE_GUEST_PANIC, 2);
    if (current_cpu) {
        cpu_stop_current();
    }
}

static void G_GNUC_PRINTF(6, 7)
hs_fault(Mhi2qHsusb *s, hwaddr off, unsigned size, bool write, uint64_t val,
         const char *fmt, ...)
{
    char msg[200];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    hs_stop(s, write ? "write" : "read", (uint64_t)s->base + off, size, val, msg);
}

/* ---- device controller core glue ---- */
static void hs_irq_update(Mhi2qHsusb *s)
{
    qemu_set_irq(s->irq_out, s->ehci_level || s->udc_level);
}

static void hs_ehci_irq(void *opaque, int n, int level)
{
    Mhi2qHsusb *s = opaque;

    s->ehci_level = level;
    hs_irq_update(s);
}

static void udc_irq(void *opaque, bool level)
{
    Mhi2qHsusb *s = opaque;

    s->udc_level = level;
    hs_irq_update(s);
}

/* The virt machine maps USB DMA directly to RAM, without the APQ DDR MPU. */
#define HS_RAM_DMA ((MemTxAttrs){ .memory = 1 })

static void hs_ehci_update_irq(Mhi2qHsusb *s)
{
    int level = (s->ehci.usbsts & USBINTR_MASK & s->ehci.usbintr) != 0;

    qemu_set_irq(s->ehci.irq, level);
}

static void hs_ehci_hse(Mhi2qHsusb *s)
{
    s->ehci.usbsts |= USBSTS_HSE;
    s->ehci.usbcmd &= ~USBCMD_RUNSTOP;
    hs_ehci_update_irq(s);
}

static void hs_nodev_bh(void *opaque);

/*
 * Under icount the no-device completion must run at a deterministic point of
 * virtual time: a main-loop BH runs whenever the host iothread gets to it.
 * A QEMU_CLOCK_VIRTUAL timer at "now" runs from the vCPU thread at an icount
 * deadline, after the EHCI worker that armed it returns.  Without icount the
 * BH is kept.
 */
static void hs_kick_nodev(Mhi2qHsusb *s)
{
    if (s->nodev_timer) {
        if (!timer_pending(s->nodev_timer)) {
            timer_mod_ns(s->nodev_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        }
    } else {
        qemu_bh_schedule(s->nodev_bh);
    }
}

static MemTxResult hs_dma_read(void *opaque, hwaddr addr, uint64_t *val,
                               unsigned size, MemTxAttrs attrs)
{
    Mhi2qHsusb *s = opaque;
    uint8_t buf[8] = { 0 };
    MemTxResult r = address_space_read(&address_space_memory, addr,
                                       HS_RAM_DMA, buf, size);

    *val = r == MEMTX_OK ? ldn_le_p(buf, size) : 0;
    if (r != MEMTX_OK) {
        hs_ehci_hse(s);
    } else if (s->ehci.working && s->nodev_bh) {
        hs_kick_nodev(s);
    }
    return r;
}

static MemTxResult hs_dma_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size, MemTxAttrs attrs)
{
    Mhi2qHsusb *s = opaque;
    uint8_t buf[8];
    MemTxResult r;

    stn_le_p(buf, size, val);
    r = address_space_write(&address_space_memory, addr,
                            HS_RAM_DMA, buf, size);
    if (r != MEMTX_OK) {
        hs_ehci_hse(s);
    }
    return r;
}

static const MemoryRegionOps hs_dma_ops = {
    .read_with_attrs = hs_dma_read,
    .write_with_attrs = hs_dma_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 8, .unaligned = true },
};

/*
 * Upstream hcd-ehci.c (ehci_state_fetchqtd) skips active qTDs when q->dev is
 * NULL instead of completing them through ehci_execute_complete's USB_RET_NODEV
 * path (QTD_TOKEN_HALT | QTD_TOKEN_XACTERR, CERR=0, USBSTS_ERRINT). Complete
 * any active no-device queue after ehci_work_bh finishes so no-device
 * enumeration (e.g. first GET_DESCRIPTOR on an empty root port) sees real
 * EHCI transaction-error completion and DDR MPU DMA checks on the qTD buffer.
 */
static void hs_complete_nodev_queues(Mhi2qHsusb *s, EHCIQueueHead *head)
{
    EHCIQueue *q;

    QTAILQ_FOREACH(q, head, next) {
        uint32_t qtd_pa, qh_pa, pid, tbytes, mps, dtoggle;
        uint32_t qtd_words[sizeof(EHCIqtd) / sizeof(uint32_t)];
        uint32_t *qh_words;
        EHCIqtd qtd;
        uint64_t v = 0;

        if (q->dev != NULL || q->qtdaddr == 0 || (q->qtdaddr & 1u) ||
            (q->qh.token & QTD_TOKEN_HALT)) {
            continue;
        }
        qtd_pa = q->qtdaddr & ~0x1fu;
        for (unsigned i = 0; i < ARRAY_SIZE(qtd_words); i++) {
            if (hs_dma_read(s, qtd_pa + i * 4u, &v, 4,
                            MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
                return;
            }
            qtd_words[i] = (uint32_t)v;
        }
        memcpy(&qtd, qtd_words, sizeof(qtd));
        if (!(qtd.token & QTD_TOKEN_ACTIVE)) {
            continue;
        }
        pid = (qtd.token & QTD_TOKEN_PID_MASK) >> QTD_TOKEN_PID_SH;
        tbytes = (qtd.token & QTD_TOKEN_TBYTES_MASK) >> QTD_TOKEN_TBYTES_SH;
        mps = (q->qh.epchar & QH_EPCHAR_MPLEN_MASK) >> QH_EPCHAR_MPLEN_SH;
        if (pid != 1u && tbytes > 0) {
            uint32_t pkt_len = (mps && tbytes > mps) ? mps : tbytes;
            uint32_t buf_pa = qtd.bufptr[0];

            if (pkt_len > 64u) {
                pkt_len = 64u;
            }
            for (uint32_t off = 0; off < pkt_len; ) {
                unsigned step = (pkt_len - off >= 4u) ? 4u : 1u;
                if (hs_dma_read(s, buf_pa + off, &v, step,
                                MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
                    return;
                }
                off += step;
            }
        }
        q->qh.current_qtd = q->qtdaddr;
        q->qh.next_qtd = qtd.next;
        q->qh.altnext_qtd = qtd.altnext;
        dtoggle = (q->qh.epchar & QH_EPCHAR_DTC)
                  ? (qtd.token & QTD_TOKEN_DTOGGLE)
                  : (q->qh.token & QTD_TOKEN_DTOGGLE);
        q->qh.token = dtoggle |
                      (qtd.token & ~(QTD_TOKEN_DTOGGLE | QTD_TOKEN_ACTIVE |
                                     QTD_TOKEN_CERR_MASK)) |
                      QTD_TOKEN_HALT | QTD_TOKEN_XACTERR;
        for (unsigned i = 0; i < 5; i++) {
            q->qh.bufptr[i] = qtd.bufptr[i];
        }
        qh_pa = q->qhaddr & ~0x1fu;
        qh_words = (uint32_t *)&q->qh;
        for (unsigned i = 3; i < sizeof(EHCIqh) / sizeof(uint32_t); i++) {
            if (hs_dma_write(s, qh_pa + i * 4u, qh_words[i], 4,
                             MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
                return;
            }
        }
        if (hs_dma_write(s, qtd_pa + 3u * 4u, q->qh.bufptr[0], 4,
                         MEMTXATTRS_UNSPECIFIED) != MEMTX_OK ||
            hs_dma_write(s, qtd_pa + 2u * 4u, q->qh.token, 4,
                         MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
            return;
        }
        s->ehci.usbsts |= USBSTS_ERRINT |
                          ((q->qh.token & QTD_TOKEN_IOC) ? USBSTS_INT : 0) |
                          (q->async ? USBSTS_REC : 0);
        hs_ehci_update_irq(s);
    }
}

static void hs_nodev_bh(void *opaque)
{
    Mhi2qHsusb *s = opaque;

    if (s->ehci.working || s->failed) {
        return;
    }
    hs_complete_nodev_queues(s, &s->ehci.aqueues);
    hs_complete_nodev_queues(s, &s->ehci.pqueues);
}

static bool udc_dma_read(void *opaque, uint32_t pa, void *buf, uint32_t len)
{
    return address_space_read(&address_space_memory, pa,
                              HS_RAM_DMA, buf, len) == MEMTX_OK;
}

static bool udc_dma_write(void *opaque, uint32_t pa, const void *buf, uint32_t len)
{
    return address_space_write(&address_space_memory, pa,
                               HS_RAM_DMA, buf, len) == MEMTX_OK;
}

static void udc_fault(void *opaque, int reg, bool write, uint32_t val, const char *why)
{
    Mhi2qHsusb *s = opaque;

    if (reg >= 0) {
        hs_stop(s, write ? "write" : "read", (uint64_t)s->base + reg, 4, val, why);
    } else {
        hs_stop(s, write ? "dma-write" : "dma-read", val, 0, 0, why);
    }
}

static void udc_note(void *opaque, const char *msg)
{
    g_autofree char *path = object_get_canonical_path(OBJECT(opaque));

    info_report("MHI2Q_USB_DEVICE_WAIT pc=0x%08" PRIx64 " dev=%s: %s",
                mhi2q_usb_current_pc(), path, msg);
}

static uint32_t ehci_rd(MemoryRegion *mr, hwaddr off, unsigned size)
{
    uint64_t v = 0;
    memory_region_dispatch_read(mr, off, &v, size_memop(size) | MO_LE,
                                MEMTXATTRS_UNSPECIFIED);
    return (uint32_t)v;
}

static void ehci_wr(MemoryRegion *mr, hwaddr off, uint32_t v)
{
    memory_region_dispatch_write(mr, off, v, MO_32 | MO_LE, MEMTXATTRS_UNSPECIFIED);
}

/* +0x90 AHBBURST, +0x98 AHBMODE, +0x9c GENCONFIG, +0xa0 GENCONFIG_2 */
static int glue_idx(hwaddr off)
{
    return off == 0x090 ? 0 : off == 0x098 ? 1 : off == 0x09c ? 2 : 3;
}

static bool host_mode(Mhi2qHsusb *s)
{
    return s->usbmode_known && (s->usbmode & 3) == 3;
}

static bool dev_mode(Mhi2qHsusb *s)
{
    return s->usbmode_known && (s->usbmode & 3) == 2;
}

/* registers of the device controller and where its POR input is missing */
static bool udc_input_missing(Mhi2qHsusb *s, hwaddr off, bool write, uint32_t val)
{
    if (off == 0x184 && !write && !s->pts_known) {
        hs_fault(s, off, 4, false, 0, "PORTSC.PTS POR not evidenced: pass pts-por");
        return true;
    }
    if (off == 0x1a4 && s->otgsc_por == UNSET32) {
        hs_fault(s, off, 4, write, val, "OTGSC POR and ID/VBUS comparator state not "
                 "evidenced (USB VBUS/ID wiring unknown): pass otgsc-por");
        return true;
    }
    return false;
}

static void native_reset(Mhi2qHsusb *s, bool power_on)
{
    /* REF: UM10315 Ch8 3.1 p114: USBCMD.RESET retains PTS and all OTGSC.
     * EX: ci.so selects PTS=2, then chip_init resets again at 0x21d4 before
     * ULPI96 at 0x5558, without another PTS rewrite. Common ChipIdea evidence,
     * not measured APQ reset behaviour. A system reset reloads explicit POR. */
    s->usbmode_known = s->usbmode_por != UNSET32;
    s->usbmode = s->usbmode_known ? s->usbmode_por : 0;
    if (power_on) {
        s->pts_known = s->pts_por != UNSET32;
        s->pts = s->pts_known ? s->pts_por : 0;
    }
    s->pr_pending = false;
    s->viewport = 0;
    timer_del(s->pr_timer);
    if (power_on) {
        ci_udc_reset(&s->udc);
    } else {
        ci_udc_soft_reset(&s->udc);
    }
    if (dev_mode(s)) {
        ci_udc_enter(&s->udc, ehci_rd(&s->ehci.mem_opreg, 0, 4), s->usbmode & 8);
    }
}

static void pr_done(void *opaque)
{
    Mhi2qHsusb *s = opaque;
    uint32_t v = ehci_rd(&s->ehci.mem_ports, 0, 4);

    /* hardware-timed end of bus reset: same effect as EHCI software PR=0
     * (QEMU core enables the port for a HS device) */
    s->pr_pending = false;
    ehci_wr(&s->ehci.mem_ports, 0, v & ~(PORTSC_PRESET | 0x2a));
}

static uint32_t portsc_read(Mhi2qHsusb *s)
{
    uint32_t v = ehci_rd(&s->ehci.mem_ports, 0, 4) & PORTSC_EHCI;
    USBDevice *dev = s->ehci.ports[0].dev;
    uint32_t pspd = 0;               /* 00 FS (also HS before the chirp) */

    if ((v & PORTSC_CONNECT) && dev) {
        if (dev->speed == USB_SPEED_LOW) {
            pspd = 1;
        } else if (dev->speed == USB_SPEED_HIGH && (v & PORTSC_PED)) {
            pspd = 2;
        }
    }
    return v | s->pts << 30 | pspd << 26;
}

static void portsc_write(Mhi2qHsusb *s, hwaddr off, uint32_t val)
{
    uint32_t pts = val >> 30;
    uint32_t hcs = (uint32_t)s->hcsparams;

    /* PSPD 27:26 is read-only: the factory RMW writes it back (0x6c4c) */
    if (val & 0x33800000) {          /* STS PTW bit25 PFSC PHCD */
        hs_fault(s, off, 4, true, val, "PORTSC STS/PTW/PFSC/PHCD writes not "
                 "evidenced in the factory init");
        return;
    }
    if (pts != 2) {
        hs_fault(s, off, 4, true, val, "PORTSC PTS=%u: only ULPI (10b) is "
                 "evidenced", pts);
        return;
    }
    if (val & PORTSC_PTC_PIC) {
        hs_fault(s, off, 4, true, val, "PORTSC port test/indicator control not "
                 "modelled");
        return;
    }
    if (s->hcsparams == UNSET64) {
        hs_fault(s, off, 4, true, val, "HCSPARAMS.PPC unknown: pass hcsparams");
        return;
    }
    if ((hcs & 0x10) && host_mode(s) && !(val & PORTSC_PPOWER)) {
        hs_fault(s, off, 4, true, val, "root port power switching off not "
                 "modelled (VBUS wiring unknown)");
        return;
    }
    s->pts = pts;
    s->pts_known = true;
    if (val & PORTSC_PRESET) {
        if (!s->port_reset_ns) {
            hs_fault(s, off, 4, true, val, "port reset duration not evidenced: "
                     "pass port-reset-ns");
            return;
        }
        if (!s->pr_pending) {
            s->pr_pending = true;
            timer_mod(s->pr_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                      (int64_t)s->port_reset_ns);
        }
    } else if (s->pr_pending) {
        val |= PORTSC_PRESET;        /* software cannot end a ChipIdea reset */
    }
    ehci_wr(&s->ehci.mem_ports, 0, val & PORTSC_EHCI);
}

static void ulpi_reset_std_regs(Mhi2qHsusb *s)
{
    static const struct { uint8_t reg, val; } std_por[] = {
        /* ULPI 1.1 Table 36 standard register reset state (REFERENCE):
         * devcfg_usb_asic_AF.so usb_ctrl_reset reads 0x15 (Debug, 0x12c4),
         * writes 0x0d=0x80 (USB Interrupt Enable Rising, 0x13c0) and
         * 0x10=0x80 (USB Interrupt Enable Falling, 0x13d0), and reads
         * 0x14 (USB Interrupt Latch, RO read-to-clear, 0x13dc). */
        { 0x04, 0x41 }, /* Function Control: XcvrSelect=01 (FS), SuspendM=1 */
        { 0x07, 0x00 }, /* Interface Control */
        { 0x0a, 0x06 }, /* OTG Control: DpPulldown=1, DmPulldown=1 */
        { 0x0d, 0x1f }, /* USB Interrupt Enable Rising */
        { 0x10, 0x1f }, /* USB Interrupt Enable Falling */
        { 0x13, 0x00 }, /* USB Interrupt Status (RO: idle bench, no VBUS/ID edge) */
        { 0x14, 0x00 }, /* USB Interrupt Latch (RO, read-to-clear) */
        { 0x15, 0x00 }, /* Debug (RO: Linestate[1:0]=00 SE0 with no peer attached) */
    };

    for (size_t i = 0; i < ARRAY_SIZE(std_por); i++) {
        uint8_t r = std_por[i].reg;
        s->ulpi[r] = std_por[i].val;
        s->ulpi_known[r >> 3] |= 1u << (r & 7);
    }
}

static void ulpi_write(Mhi2qHsusb *s, hwaddr off, uint32_t val)
{
    uint8_t reg = (val >> 16) & 0xff;
    uint8_t data = val & 0xff;

    if (!(val & ULPI_RUN)) {
        hs_fault(s, off, 4, true, val, "ULPI viewport write without RUN not evidenced");
        return;
    }
    if (val & (ULPI_WU | (7u << 24))) {
        hs_fault(s, off, 4, true, val, "ULPI wakeup/port field not evidenced");
        return;
    }
    if (!s->pts_known || s->pts != 2) {
        hs_fault(s, off, 4, true, val, "ULPI access while PORTSC.PTS is not ULPI");
        return;
    }
    if (val & ULPI_RW) {
        if (reg >= 0x04 && reg <= 0x12) {
            /* ULPI 1.1 Table 36 R/W triplet registers (Write, Set +1, Clear +2) */
            uint8_t base = 0x04 + ((reg - 0x04) / 3) * 3;
            uint8_t op = (reg - 0x04) % 3;

            if (op == 0) {
                s->ulpi[base] = data;
            } else if (op == 1) {
                s->ulpi[base] |= data;
            } else {
                s->ulpi[base] &= ~data;
            }
            if (base == 0x04 && (s->ulpi[0x04] & 0x20)) {
                /* Function Control Reset (bit 5) resets standard regs and self-clears */
                ulpi_reset_std_regs(s);
            }
            s->ulpi_known[base >> 3] |= 1u << (base & 7);
            s->viewport = val & ~ULPI_RUN;
            return;
        }
        /* PHY tuning registers the factory writes (integrated APQ8064 HS PHY:
         * Linux board-8064.c phy_init_seq uses 0x81/0x82, REFERENCE) */
        if (!(reg >= 0x80 && reg <= 0x83) && reg != 0x96) {
            hs_fault(s, off, 4, true, val, "ULPI PHY register 0x%02x write not "
                     "evidenced", reg);
            return;
        }
        s->ulpi[reg] = data;
        s->ulpi_known[reg >> 3] |= 1u << (reg & 7);
        s->viewport = val & ~ULPI_RUN;
        return;
    }
    if (!(s->ulpi_known[reg >> 3] >> (reg & 7) & 1)) {
        hs_fault(s, off, 4, false, val, "ULPI PHY register 0x%02x read: POR/identity "
                 "not evidenced", reg);
        return;
    }
    /* ASSUME: ULPI transfer time (a few 60 MHz clocks) is below one poll */
    s->viewport = (val & ~(ULPI_RUN | 0xff00u)) | (uint32_t)s->ulpi[reg] << 8;
    if (reg == 0x14) {
        /* ULPI 1.1 Table 36: USB Interrupt Latch (0x14) is cleared on read */
        s->ulpi[0x14] = 0;
    }
}

static uint64_t hs_read(void *opaque, hwaddr off, unsigned size)
{
    Mhi2qHsusb *s = opaque;
    int g;

    if (off == 0x100 && (size == 1 || size == 4)) {
        /* Factory byte read; full read-only word also documented by APQ8064
         * HRD Rev.C p.7959: 0x01000040, matching this EHCI core layout. */
        return ehci_rd(&s->ehci.mem_caps, 0, size);
    }
    if (off == 0x102 && size == 2) {
        return ehci_rd(&s->ehci.mem_caps, 2, 2);      /* HCIVERSION, discarded */
    }
    if (size != 4) {
        hs_fault(s, off, size, false, 0, "access size not evidenced");
        return 0;
    }
    if (dev_mode(s) && ci_udc_owns(off)) {
        if (udc_input_missing(s, off, false, 0)) {
            return 0;
        }
        if (off == 0x184) {          /* PTS is the native PHY-interface state */
            return ci_udc_read(&s->udc, off) | s->pts << 30;
        }
        return ci_udc_read(&s->udc, off);
    }
    if (dev_mode(s) && off >= OP && off != 0x170 && off != 0x1a8 && off != 0x240) {
        hs_fault(s, off, 4, false, 0, "device-mode register not modelled");
        return 0;
    }
    switch (off) {
    case 0x000: case 0x00c:          /* ID, HWDEVICE: only logged by ci.so */
        if ((off ? s->ci_hwdevice : s->ci_id) == UNSET32) {
            hs_fault(s, off, 4, false, 0, "ChipIdea %s not evidenced: pass %s",
                     off ? "HWDEVICE" : "ID", off ? "ci-hwdevice" : "ci-id");
            return 0;
        }
        return off ? s->ci_hwdevice : s->ci_id;
    case 0x124:                      /* DCCPARAMS: DC bit7, DEN 4:0 (0x26b0) */
        if (s->dccparams == UNSET32) {
            hs_fault(s, off, 4, false, 0, "DCCPARAMS not evidenced: pass dccparams");
            return 0;
        }
        return s->dccparams;
    case 0x090: case 0x098: case 0x09c: case 0x0a0:
        g = glue_idx(off);
        if (!(s->glue_known >> g & 1)) {
            hs_fault(s, off, 4, false, 0, "MSM glue register POR not evidenced%s",
                     off == 0x0a0 ? ": pass genconfig2-por" : "");
            return 0;
        }
        return s->glue[g];
    case 0x104:
    case 0x108:
        if ((off == 0x104 ? s->hcsparams : s->hccparams) == UNSET64) {
            hs_fault(s, off, 4, false, 0, "%s not evidenced: pass %s",
                     off == 0x104 ? "HCSPARAMS" : "HCCPARAMS",
                     off == 0x104 ? "hcsparams" : "hccparams");
            return 0;
        }
        return off == 0x104 ? s->hcsparams : s->hccparams;
    case 0x140: case 0x144: case 0x148: case 0x14c:
        return ehci_rd(&s->ehci.mem_opreg, off - OP, 4);
    case 0x154: case 0x158:
        if (!host_mode(s)) {
            break;
        }
        return ehci_rd(&s->ehci.mem_opreg, off - OP, 4);
    case 0x170:
        if (!s->pts_known) {
            hs_fault(s, off, 4, false, 0, "ULPI sync state needs PTS: pass pts-por");
            return 0;
        }
        return s->viewport | (s->pts == 2 ? ULPI_SS : 0);
    case 0x184:
        if (!s->pts_known) {
            hs_fault(s, off, 4, false, 0, "PORTSC.PTS POR not evidenced: pass pts-por");
            return 0;
        }
        return portsc_read(s);
    case 0x1a8:
        if (!s->usbmode_known) {
            hs_fault(s, off, 4, false, 0, "USBMODE POR not evidenced: pass usbmode-por");
            return 0;
        }
        return s->usbmode;
    case 0x240:
        if (!s->hs_phy_ctrl_known) {
            hs_fault(s, off, 4, false, 0,
                     "HS_PHY_CTRL POR not evidenced: pass hs-phy-ctrl-por");
            return 0;
        }
        return s->hs_phy_ctrl;
    }
    hs_fault(s, off, 4, false, 0, "%s register not modelled",
             host_mode(s) || off < OP ? "HSUSB" : "idle-mode");
    return 0;
}

static void hs_write(void *opaque, hwaddr off, uint64_t v64, unsigned size)
{
    Mhi2qHsusb *s = opaque;
    uint32_t val = (uint32_t)v64;
    static const uint32_t glue_val[4] = { 0, 8, 0xc90, 0 };
    int g;

    if (size != 4) {
        hs_fault(s, off, size, true, val, "access size not evidenced");
        return;
    }
    if (dev_mode(s) && ci_udc_owns(off) && !(off == 0x140 && (val & USBCMD_HCRESET))) {
        if (udc_input_missing(s, off, true, val)) {
            return;
        }
        if (off == 0x184 && val >> 30 != 2) {
            hs_fault(s, off, 4, true, val, "PORTSC PTS=%u: only ULPI (10b) is "
                     "evidenced", val >> 30);
            return;
        }
        ci_udc_write(&s->udc, off, off == 0x184 ? val & 0x3fffffffu : val);
        if (off == 0x184 && !s->udc.failed) {
            s->pts = val >> 30;
            s->pts_known = true;
        }
        return;
    }
    if (dev_mode(s) && off >= OP && off != 0x140 && off != 0x170 && off != 0x1a8 &&
        off != 0x240) {
        hs_fault(s, off, 4, true, val, "device-mode register not modelled");
        return;
    }
    switch (off) {
    case 0x090: case 0x098: case 0x09c:
        g = glue_idx(off);
        if (val != glue_val[g]) {
            hs_fault(s, off, 4, true, val, "MSM glue value not evidenced (factory "
                     "writes %#x)", glue_val[g]);
            return;
        }
        s->glue[g] = val;
        s->glue_known |= 1u << g;
        return;
    case 0x0a0:
        /* ci.so RMWs bit7 only (0x54dc/0x54ec); SESS_VLD_CTRL_EN, REF LK
         * target_usb_init on MSM8974/8916/8084 (sibling chips) */
        if (!(s->glue_known & 8)) {
            hs_fault(s, off, 4, true, val, "GENCONFIG_2 POR not evidenced: pass "
                     "genconfig2-por");
            return;
        }
        if ((val ^ s->glue[3]) & ~0x80u) {
            hs_fault(s, off, 4, true, val, "GENCONFIG_2 bits other than bit7 not "
                     "evidenced");
            return;
        }
        s->glue[3] = val;
        s->udc.sess_vld_en = val & 0x80;
        return;
    case 0x140:
        if (val & USBCMD_HCRESET) {
            ehci_wr(&s->ehci.mem_opreg, 0, val);
            native_reset(s, false);
            return;
        }
        if (val & ~(0x00ff0000u | 0x0b7d | (1u << 25) | (3u << 29))) {
            hs_fault(s, off, 4, true, val, "USBCMD bits not evidenced");
            return;
        }
        if (val & (USBCMD_LHCR | USBCMD_FLS)) {
            hs_fault(s, off, 4, true, val, "USBCMD light reset/frame list size "
                     "not modelled");
            return;
        }
        if ((val & USBCMD_RUNSTOP) && !host_mode(s)) {
            hs_fault(s, off, 4, true, val, "run with USBMODE.CM idle not modelled");
            return;
        }
        ehci_wr(&s->ehci.mem_opreg, 0, val);
        return;
    case 0x148:
        if (val & ~USBINTR_MASK) {
            hs_fault(s, off, 4, true, val, "USBINTR ChipIdea-specific bits not modelled");
            return;
        }
        /* fall through */
    case 0x144: case 0x14c:
        ehci_wr(&s->ehci.mem_opreg, off - OP, val);
        return;
    case 0x154: case 0x158:
        if (!host_mode(s)) {
            break;
        }
        ehci_wr(&s->ehci.mem_opreg, off - OP, val);
        return;
    case 0x170:
        ulpi_write(s, off, val);
        return;
    case 0x180:
        ehci_wr(&s->ehci.mem_opreg, 0x40, val);
        return;
    case 0x184:
        portsc_write(s, off, val);
        return;
    case 0x1a8:
        if (val & ~0x1bu || (val & 3) == 1 || (val & 3) == 0) {
            hs_fault(s, off, 4, true, val, "USBMODE value not evidenced (factory: "
                     "CM=3 host [+SDIS], 0x1a device)");
            return;
        }
        if (s->usbmode_known && (s->usbmode & 3) && (s->usbmode & 3) != (val & 3)) {
            hs_fault(s, off, 4, true, val, "USBMODE CM change without controller "
                     "reset not modelled");
            return;
        }
        if ((val & 3) == 3 && s->dccparams != UNSET32 &&
            !(s->dccparams & CI_DCC_HC)) {
            hs_fault(s, off, 4, true, val, "host mode requires DCCPARAMS.HC");
            return;
        }
        if ((val & 3) == 2 && !dev_mode(s)) {
            if (s->dccparams == UNSET32) {
                hs_fault(s, off, 4, true, val, "device mode needs DCCPARAMS.DEN: pass "
                         "dccparams");
                return;
            }
            if (!(s->dccparams & CI_DCC_DC) || !(s->dccparams & 0x1f)) {
                hs_fault(s, off, 4, true, val,
                         "device mode requires DCCPARAMS.DC and DEN in 1..16");
                return;
            }
            /* one physical USBCMD: the device side starts from its value */
            if (!ci_udc_enter(&s->udc, ehci_rd(&s->ehci.mem_opreg, 0, 4), val & 8)) {
                return;
            }
        }
        s->usbmode = val;
        s->usbmode_known = true;
        return;
    case 0x240:
        /* APQ8064 HRD Rev.C pp. 7677/7904/8011 USBn_HS_USB_OTG_HS_PHY_CTRL:
         * devcfg_usb_asic_AF.so usb_ctrl_reset RMWs bit 0 (0x11d0..0x11ec). */
        if (!s->hs_phy_ctrl_known) {
            hs_fault(s, off, 4, true, val,
                     "HS_PHY_CTRL POR not evidenced: pass hs-phy-ctrl-por");
            return;
        }
        if (val & ~0x1fffu) {
            hs_fault(s, off, 4, true, val,
                     "HS_PHY_CTRL reserved bits 31:13 must be zero (HRD +0x240)");
            return;
        }
        s->hs_phy_ctrl = val;
        return;
    }
    hs_fault(s, off, 4, true, val, "%s register not modelled",
             host_mode(s) || off < OP ? "HSUSB" : "idle-mode");
}

/* A scheduled shutdown alone cannot tell another real DMA master that this
 * beat failed. Never return MEMTX_OK/zero for a refused native register. */
static MemTxResult hs_read_attrs(void *opaque, hwaddr off, uint64_t *data,
                                  unsigned size, MemTxAttrs attrs)
{
    Mhi2qHsusb *s = opaque;
    (void)attrs;
    if (s->failed || s->udc.failed) { return MEMTX_ERROR; }
    uint64_t value = hs_read(opaque, off, size);
    if (s->failed || s->udc.failed) { return MEMTX_ERROR; }
    *data = value;
    return MEMTX_OK;
}

static MemTxResult hs_write_attrs(void *opaque, hwaddr off, uint64_t value,
                                   unsigned size, MemTxAttrs attrs)
{
    Mhi2qHsusb *s = opaque;
    (void)attrs;
    if (s->failed || s->udc.failed) { return MEMTX_ERROR; }
    hs_write(opaque, off, value, size);
    return (s->failed || s->udc.failed) ? MEMTX_ERROR : MEMTX_OK;
}

static const MemoryRegionOps hs_ops = {
    .read_with_attrs = hs_read_attrs,
    .write_with_attrs = hs_write_attrs,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- x-test-host: explicit TEST-ONLY USB host on the device port ---- */
static int hexbytes(const char *h, uint8_t *b, int max)
{
    int n = 0;
    unsigned v;

    for (; h[0] && h[1] && n < max; h += 2) {
        if (sscanf(h, "%2x", &v) != 1) {
            return -1;
        }
        b[n++] = v;
    }
    return *h ? -1 : n;
}

static char *test_op_get(Object *obj, Error **errp)
{
    Mhi2qHsusb *s = MHI2Q_HSUSB(obj);

    return g_strdup(s->test_reply ? s->test_reply : "");
}

/* ops: attach hs|fs, detach, reset, reset-end, suspend, resume,
 * setup <addr> <16 hex>, in <addr> <ep> <max>, out <addr> <ep> [hex];
 * reply (read back the same property): ack [hex] | nak | stall | timeout | fault */
static void test_op_set(Object *obj, const char *op, Error **errp)
{
    static const char *const res[] = { "ack", "nak", "stall", "timeout", "fault" };
    Mhi2qHsusb *s = MHI2Q_HSUSB(obj);
    char hex[2 * 1024 + 1] = "";
    uint8_t buf[1024];
    unsigned a, e, m;
    uint32_t len = 0;
    int r, n;

    if (!s->test_host) {
        error_setg(errp, "x-test-op needs x-test-host=on (TEST-ONLY USB host peer)");
        return;
    }
    if (sscanf(op, "setup %u %16s", &a, hex) == 2 && hexbytes(hex, buf, 8) == 8) {
        r = ci_udc_peer_setup(&s->udc, a, buf);
    } else if (sscanf(op, "in %u %u %u", &a, &e, &m) == 3 && m <= sizeof(buf)) {
        r = ci_udc_peer_in(&s->udc, a, e, buf, m, &len);
    } else if ((n = sscanf(op, "out %u %u %2048s", &a, &e, hex)) >= 2 &&
               (len = n == 3 ? hexbytes(hex, buf, sizeof(buf)) : 0) != (uint32_t)-1) {
        r = ci_udc_peer_out(&s->udc, a, e, buf, len);
        len = 0;
    } else if (!strcmp(op, "attach hs") || !strcmp(op, "attach fs")) {
        r = ci_udc_peer_attach(&s->udc, op[7] == 'h');
    } else if (!strcmp(op, "detach")) {
        r = ci_udc_peer_detach(&s->udc);
    } else if (!strcmp(op, "reset") || !strcmp(op, "reset-end")) {
        r = ci_udc_peer_reset(&s->udc, !op[5]);
    } else if (!strcmp(op, "suspend") || !strcmp(op, "resume")) {
        r = ci_udc_peer_suspend(&s->udc, op[1] == 'u');
    } else {
        error_setg(errp, "unknown x-test-op '%s'", op);
        return;
    }
    g_free(s->test_reply);
    s->test_reply = g_strdup(res[r]);
    if (r == CI_ACK && len) {
        g_autofree char *data = g_malloc(2 * len + 1);

        for (uint32_t i = 0; i < len; i++) {
            sprintf(data + 2 * i, "%02x", buf[i]);
        }
        g_free(s->test_reply);
        s->test_reply = g_strdup_printf("ack %s", data);
    }
}

static void hs_init(Object *obj)
{
    Mhi2qHsusb *s = MHI2Q_HSUSB(obj);
    EHCIState *e = &s->ehci;

    e->capsbase = 0x100;
    e->opregbase = OP;
    e->portscbase = 0x44;
    e->portnr = 1;                   /* ChipIdea single root port */
    memory_region_init_io(&s->dma_mr, obj, &hs_dma_ops, s, "mhi2q-hsusb-dma",
                          1ULL << 32);
    s->dma_mr.disable_reentrancy_guard = true;
    address_space_init(&s->dma_as, &s->dma_mr, "mhi2q-hsusb-dma");
    e->as = &s->dma_as;              /* ASSUME: USB masters not behind an SMMU */
    usb_ehci_init(e, DEVICE(obj));
    /* 4 KiB window (devices-8064.c SZ_4K; driver maps 0xb00); the EHCI
     * container e->mem stays unmapped: every access goes through hs_ops */
    memory_region_init_io(&s->iomem, obj, &hs_ops, s, "mhi2q-hsusb", 0x1000);
    /* hs_ops forwards into the EHCI core regions of the same device; their
     * own re-entrancy guard stays active, the outer window must not hold it */
    s->iomem.disable_reentrancy_guard = true;
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    object_property_add_str(obj, "x-test-op", test_op_get, test_op_set);
}

static void hs_realize(DeviceState *dev, Error **errp)
{
    Mhi2qHsusb *s = MHI2Q_HSUSB(dev);

    if (s->hcsparams != UNSET64 &&
        ((s->hcsparams & 0xf) != 1 || (s->hcsparams & 0xff00) ||
         (s->hcsparams >> 32))) {
        error_setg(errp, "hcsparams %#" PRIx64 ": the ChipIdea model has one root "
                   "port and no companion controllers", s->hcsparams);
        return;
    }
    /* programmable frame list (bit1) is accepted: the factory default list
     * is 1024 entries (FLS 00); any FLS write faults in hs_write */
    if (s->hccparams != UNSET64 && ((s->hccparams & 0xff01) || (s->hccparams >> 32))) {
        error_setg(errp, "hccparams %#" PRIx64 ": 64-bit addressing and extended "
                   "capabilities are not supported by the EHCI core", s->hccparams);
        return;
    }
    if (s->pts_por != UNSET32 && s->pts_por > 3) {
        error_setg(errp, "pts-por must be 0..3");
        return;
    }
    if (s->usbmode_por != UNSET32 && (s->usbmode_por & ~0x1fu)) {
        error_setg(errp, "usbmode-por must be a USBMODE value 0..0x1f");
        return;
    }
    if (s->dccparams != UNSET32 && !ci_udc_caps_valid(s->dccparams)) {
        error_setg(errp, "dccparams: reserved bits must be zero, DEN must be 0..%d "
                   "and DEN must be zero when DC=0", CI_UDC_MAX_EP);
        return;
    }
    /* Explicit diagnostic reset modes must obey the same capability contract
     * as a guest USBMODE write; HRD reference POR itself is idle (zero). */
    if (s->usbmode_por != UNSET32 && (s->usbmode_por & 3) == 2 &&
        (s->dccparams == UNSET32 || !(s->dccparams & CI_DCC_DC) ||
         !(s->dccparams & 0x1f))) {
        error_setg(errp, "usbmode-por device mode requires explicit DCCPARAMS.DC "
                   "and DEN in 1..16");
        return;
    }
    if (s->usbmode_por != UNSET32 && (s->usbmode_por & 3) == 3 &&
        s->dccparams != UNSET32 && !(s->dccparams & CI_DCC_HC)) {
        error_setg(errp, "usbmode-por host mode requires DCCPARAMS.HC");
        return;
    }
    if (s->otgsc_por != UNSET32 && (s->otgsc_por & ~0xffffu)) {
        error_setg(errp, "otgsc-por: control/line bits 15:0 only (interrupts reset to 0)");
        return;
    }
    if (s->hs_phy_ctrl_por != UNSET32 && (s->hs_phy_ctrl_por & ~0x1fffu)) {
        error_setg(errp, "hs-phy-ctrl-por: reserved bits 31:13 must be zero (HRD +0x240)");
        return;
    }
    if (s->ulpi_vendor_id != UNSET32 && s->ulpi_vendor_id > 0xffffu) {
        error_setg(errp, "ulpi-vendor-id must be 0..0xffff");
        return;
    }
    if (s->ulpi_product_id != UNSET32 && s->ulpi_product_id > 0xffffu) {
        error_setg(errp, "ulpi-product-id must be 0..0xffff");
        return;
    }
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq_out);
    s->ehci.irq = qemu_allocate_irq(hs_ehci_irq, s, 0);
    usb_ehci_realize(&s->ehci, dev, errp);
    if (*errp) {
        return;
    }
    s->pr_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, pr_done, s);
    s->nodev_bh = qemu_bh_new(hs_nodev_bh, s);
    s->nodev_timer = icount_enabled()
        ? timer_new_ns(QEMU_CLOCK_VIRTUAL, hs_nodev_bh, s) : NULL;
    s->udc_ops = (CiUdcOps) { s, udc_dma_read, udc_dma_write, udc_irq, udc_fault, udc_note };
    ci_udc_init(&s->udc, &s->udc_ops, s->dccparams == UNSET32 ? 0 : s->dccparams,
                s->otgsc_por == UNSET32 ? 0 : s->otgsc_por);
    s->udc.diagnostic_atomic_dma = s->diagnostic_atomic_udc;
    if (s->diagnostic_atomic_udc) {
        warn_report("MHI2Q_USB_DIAGNOSTIC atomic UDC DMA: no native timing/clock/arbitration proof");
    }
}

static void hs_unrealize(DeviceState *dev)
{
    Mhi2qHsusb *s = MHI2Q_HSUSB(dev);

    if (s->nodev_bh) {
        qemu_bh_delete(s->nodev_bh);
        s->nodev_bh = NULL;
    }
    if (s->nodev_timer) {
        timer_free(s->nodev_timer);
        s->nodev_timer = NULL;
    }
    timer_free(s->pr_timer);
    usb_ehci_unrealize(&s->ehci, dev);
    qemu_free_irq(s->ehci.irq);
    g_free(s->test_reply);
    s->test_reply = NULL;
}

static void hs_finalize(Object *obj)
{
    Mhi2qHsusb *s = MHI2Q_HSUSB(obj);

    usb_ehci_finalize(&s->ehci);
    address_space_destroy(&s->dma_as);
}

static void hs_reset(DeviceState *dev)
{
    Mhi2qHsusb *s = MHI2Q_HSUSB(dev);

    if (s->nodev_bh) {
        qemu_bh_cancel(s->nodev_bh);
    }
    if (s->nodev_timer) {
        timer_del(s->nodev_timer);
    }
    s->udc.failed = false;
    s->failed = false;
    ehci_reset(&s->ehci);
    native_reset(s, true);
    s->glue_known = 0;
    if (s->genconfig2_por != UNSET32) {
        s->glue[3] = s->genconfig2_por;
        s->glue_known |= 8;
    }
    /* the line (test host) is physical and survives a system reset */
    s->udc.sess_vld_en = s->glue_known & 8 && s->glue[3] & 0x80;
    s->hs_phy_ctrl_known = s->hs_phy_ctrl_por != UNSET32;
    s->hs_phy_ctrl = s->hs_phy_ctrl_known ? s->hs_phy_ctrl_por : 0;
    memset(s->ulpi, 0, sizeof(s->ulpi));
    memset(s->ulpi_known, 0, sizeof(s->ulpi_known));
    ulpi_reset_std_regs(s);
    if (s->ulpi_vendor_id != UNSET32) {
        s->ulpi[0x00] = s->ulpi_vendor_id & 0xffu;
        s->ulpi[0x01] = (s->ulpi_vendor_id >> 8) & 0xffu;
        s->ulpi_known[0] |= 0x03u;
    }
    if (s->ulpi_product_id != UNSET32) {
        s->ulpi[0x02] = s->ulpi_product_id & 0xffu;
        s->ulpi[0x03] = (s->ulpi_product_id >> 8) & 0xffu;
        s->ulpi_known[0] |= 0x0cu;
    }
}

static int hs_post_load(void *opaque, int version_id)
{
    Mhi2qHsusb *s = opaque;
    (void)version_id;
    if (s->udc.diagnostic_atomic_dma != s->diagnostic_atomic_udc) {
        error_report("MHI2Q_USB_MIGRATION_REFUSED diagnostic-atomic-udc profile mismatch");
        return -EINVAL;
    }
    if (!s->diagnostic_atomic_udc && s->udc.stat) {
        error_report("MHI2Q_USB_MIGRATION_REFUSED native UDC has unqualified ready state");
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_ci_udc_ep = {
    .name = "mhi2q-ci-udc-ep",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(dtd, CiUdcEp),
        VMSTATE_UINT32(next, CiUdcEp),
        VMSTATE_UINT32(token, CiUdcEp),
        VMSTATE_UINT32_ARRAY(page, CiUdcEp, 5),
        VMSTATE_UINT32(total, CiUdcEp),
        VMSTATE_UINT32(maxpkt, CiUdcEp),
        VMSTATE_BOOL(zlt, CiUdcEp),
        VMSTATE_BOOL(zlp_pending, CiUdcEp),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_ci_udc = {
    .name = "mhi2q-ci-udc",
    .version_id = 3,
    .minimum_version_id = 3,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(address_revision, CiUdc),
        VMSTATE_UINT64(lifetime, CiUdc),
        VMSTATE_BOOL(lifetime_exhausted, CiUdc),
        VMSTATE_BOOL(diagnostic_atomic_dma, CiUdc),
        VMSTATE_BOOL(slom, CiUdc),
        VMSTATE_BOOL(sess_vld_en, CiUdc),
        VMSTATE_UINT32(usbcmd, CiUdc),
        VMSTATE_UINT32(usbsts, CiUdc),
        VMSTATE_UINT32(usbintr, CiUdc),
        VMSTATE_UINT32(deviceaddr, CiUdc),
        VMSTATE_UINT32(eplist, CiUdc),
        VMSTATE_UINT32(pfsc, CiUdc),
        VMSTATE_UINT32(otgsc, CiUdc),
        VMSTATE_UINT32(endptnak, CiUdc),
        VMSTATE_UINT32(endptnaken, CiUdc),
        VMSTATE_UINT32(setupstat, CiUdc),
        VMSTATE_UINT32(stat, CiUdc),
        VMSTATE_UINT32(complete, CiUdc),
        VMSTATE_UINT32_ARRAY(epctrl, CiUdc, CI_UDC_MAX_EP),
        VMSTATE_UINT8(addr, CiUdc),
        VMSTATE_UINT8(staged_addr, CiUdc),
        VMSTATE_BOOL(staged, CiUdc),
        VMSTATE_BOOL(peer, CiUdc),
        VMSTATE_BOOL(peer_hs, CiUdc),
        VMSTATE_BOOL(in_reset, CiUdc),
        VMSTATE_BOOL(suspended, CiUdc),
        VMSTATE_BOOL(hs, CiUdc),
        VMSTATE_BOOL(failed, CiUdc),
        VMSTATE_STRUCT_ARRAY(ep, CiUdc, 2 * CI_UDC_MAX_EP, 1, vmstate_ci_udc_ep, CiUdcEp),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription hs_vmstate = {
    .name = TYPE_MHI2Q_HSUSB,
    .version_id = 3,
    .minimum_version_id = 3,
    .post_load = hs_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(ehci, Mhi2qHsusb, 2, vmstate_ehci, EHCIState),
        VMSTATE_UINT32_ARRAY(glue, Mhi2qHsusb, 4),
        VMSTATE_UINT8(glue_known, Mhi2qHsusb),
        VMSTATE_UINT32(usbmode, Mhi2qHsusb),
        VMSTATE_BOOL(usbmode_known, Mhi2qHsusb),
        VMSTATE_UINT32(pts, Mhi2qHsusb),
        VMSTATE_BOOL(pts_known, Mhi2qHsusb),
        VMSTATE_BOOL(pr_pending, Mhi2qHsusb),
        VMSTATE_TIMER_PTR(pr_timer, Mhi2qHsusb),
        VMSTATE_UINT32(viewport, Mhi2qHsusb),
        VMSTATE_UINT8_ARRAY(ulpi, Mhi2qHsusb, 256),
        VMSTATE_UINT8_ARRAY(ulpi_known, Mhi2qHsusb, 32),
        VMSTATE_UINT32(hs_phy_ctrl, Mhi2qHsusb),
        VMSTATE_BOOL(hs_phy_ctrl_known, Mhi2qHsusb),
        VMSTATE_STRUCT(udc, Mhi2qHsusb, 1, vmstate_ci_udc, CiUdc),
        VMSTATE_BOOL(ehci_level, Mhi2qHsusb),
        VMSTATE_BOOL(udc_level, Mhi2qHsusb),
        VMSTATE_END_OF_LIST()
    }
};

static Property hs_props[] = {
    DEFINE_PROP_UINT32("base", Mhi2qHsusb, base, 0),
    DEFINE_PROP_UINT64("hcsparams", Mhi2qHsusb, hcsparams, UNSET64),
    DEFINE_PROP_UINT64("hccparams", Mhi2qHsusb, hccparams, UNSET64),
    DEFINE_PROP_UINT32("pts-por", Mhi2qHsusb, pts_por, UNSET32),
    DEFINE_PROP_UINT32("usbmode-por", Mhi2qHsusb, usbmode_por, UNSET32),
    DEFINE_PROP_UINT64("port-reset-ns", Mhi2qHsusb, port_reset_ns, 0),
    DEFINE_PROP_UINT32("maxframes", Mhi2qHsusb, ehci.maxframes, 128),
    DEFINE_PROP_UINT32("dccparams", Mhi2qHsusb, dccparams, UNSET32),
    DEFINE_PROP_UINT32("ci-id", Mhi2qHsusb, ci_id, UNSET32),
    DEFINE_PROP_UINT32("ci-hwdevice", Mhi2qHsusb, ci_hwdevice, UNSET32),
    DEFINE_PROP_UINT32("genconfig2-por", Mhi2qHsusb, genconfig2_por, UNSET32),
    DEFINE_PROP_UINT32("otgsc-por", Mhi2qHsusb, otgsc_por, UNSET32),
    DEFINE_PROP_UINT32("hs-phy-ctrl-por", Mhi2qHsusb, hs_phy_ctrl_por, UNSET32),
    DEFINE_PROP_UINT32("ulpi-vendor-id", Mhi2qHsusb, ulpi_vendor_id, UNSET32),
    DEFINE_PROP_UINT32("ulpi-product-id", Mhi2qHsusb, ulpi_product_id, UNSET32),
    DEFINE_PROP_BOOL("diagnostic-atomic-udc", Mhi2qHsusb, diagnostic_atomic_udc, false),
    DEFINE_PROP_BOOL("x-test-host", Mhi2qHsusb, test_host, false),
    DEFINE_PROP_END_OF_LIST(),
};

static void hs_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = hs_realize;
    dc->unrealize = hs_unrealize;
    dc->reset = hs_reset;
    dc->vmsd = &hs_vmstate;
    dc->desc = "APQ8064 HSUSB (ChipIdea + MSM glue), host and device mode, W12";
    dc->user_creatable = false;
    device_class_set_props(dc, hs_props);
    set_bit(DEVICE_CATEGORY_USB, dc->categories);
}

static const TypeInfo hs_info = {
    .name = TYPE_MHI2Q_HSUSB,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Mhi2qHsusb),
    .instance_init = hs_init,
    .instance_finalize = hs_finalize,
    .class_init = hs_class_init,
};

static void hs_register(void)
{
    type_register_static(&hs_info);
}
type_init(hs_register)
