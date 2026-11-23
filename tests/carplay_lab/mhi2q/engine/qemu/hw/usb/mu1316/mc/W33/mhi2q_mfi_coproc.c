/* SPDX-License-Identifier: GPL-2.0-or-later
 * MHI2Q W33: QOM I2C slave wrapper of the standalone MFi coprocessor register
 * core (mfi_coproc.c), on the I2C bus of mhi2q-s2530-bridge, address 0x11.
 *
 * Default (no properties): the chip ACKs its address but has no crypto
 * profile, so every register select is NACKed and reported (strict: the
 * machine stops).  Identity, certificate and signatures of the fitted chip
 * are UNKNOWN and never invented here.
 *
 * profile=2.0c|3.0 selects the register block sizes (mfi_profile_2_0c /
 * mfi_profile_3_0, secondary public MFi material, ASSUME until the fitted
 * revision is read through the guest path).  Profiles are not interchangeable.
 *
 * auth-chardev=<id> is the ONLY way to connect a crypto backend.  It is an
 * explicit, labelled DIAGNOSTIC opt-in (realize prints a warning): the host
 * process on the other side (tests/work-packages/W33/mfi_auth_backend.py for
 * the existing public DiPlay P-256 fixture backend) is not the fitted chip.
 * Synchronous framed RPC, like the backends/tpm emulator control channel:
 *   request  u8 op, u16 BE length, payload
 *   response u8 status, u16 BE length, payload
 *   'H' -> profile name (must equal the profile property, else realize fails)
 *   'I' -> 8 identity bytes 0x00..0x03 + 0x04[4], or status 0xFF (UNKNOWN)
 *   'C' -> certificate bytes, or 0xFF
 *   'S' challenge -> signature (status 0), chip error code (1..0xFE), 0xFF refused
 * Payload bytes (challenge, signature, certificate) are never logged.
 *
 * nRESET: named GPIO in "nreset" (wire to mhi2q-s2530-bridge hub-gpio[16]);
 * level -1 = not driven, then nreset-pull decides: -1 UNKNOWN (default:
 * addressing NACKed and reported), 0 pulled low, 1 pulled high.
 * sign-ns / ready-ns: 0 = timing not modelled (ASSUME, chip timing UNKNOWN).
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "hw/i2c/i2c.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "chardev/char-fe.h"
#include "migration/vmstate.h"
#include "sysemu/runstate.h"
#include "hw/core/cpu.h"
#include "sysemu/cpus.h"
#include "../W12/mhi2q_usb_transport.h"
#include "mhi2q_s2530_bridge.h"
#include "mfi_coproc.c"

OBJECT_DECLARE_SIMPLE_TYPE(Mhi2qMfiState, MHI2Q_MFI_COPROC)

#define MFI_RPC_MAX (MFI_MAX_CERT_PAGES * MFI_CERT_PAGE)

struct Mhi2qMfiState {
    I2CSlave parent_obj;
    MfiCoproc *core;
    MfiCryptoProfile profile;
    MfiIdentity identity;
    CharBackend chr;
    char *profile_name;
    char *identity_hex;         /* labelled input: registers 0x00..0x04, 16 hex digits */
    int32_t nreset_pull;
    int nreset_level;           /* last input level, -1 not driven */
    uint64_t sign_ns, ready_ns;
    bool strict;
    bool failed;
    uint8_t rpc[MFI_RPC_MAX];
};

static int64_t mq_now(void *opaque)
{
    (void)opaque;
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static uint64_t mq_pc(void *opaque)
{
    (void)opaque;
    return mhi2q_usb_current_pc();
}

static void mq_bad(void *opaque, uint8_t addr7, int reg, const char *msg, uint64_t pc)
{
    Mhi2qMfiState *s = opaque;

    error_report("MHI2Q_MFI_UNMODELED addr=0x%02x reg=%d pc=0x%08" PRIx64
                 " why=\"%s\"", addr7, reg, pc, msg);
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

/* One RPC; returns the status byte (0xFF on any I/O or framing error). */
static int mq_rpc(Mhi2qMfiState *s, uint8_t op, const uint8_t *in, size_t n,
                  uint8_t *out, size_t max, size_t *len)
{
    uint8_t hdr[3] = { op, (uint8_t)(n >> 8), (uint8_t)n };
    size_t rlen;

    *len = 0;
    if (n > 0xffff || qemu_chr_fe_write_all(&s->chr, hdr, 3) != 3 ||
        (n && qemu_chr_fe_write_all(&s->chr, in, n) != (int)n) ||
        qemu_chr_fe_read_all(&s->chr, hdr, 3) != 3) {
        return 0xff;
    }
    rlen = (size_t)hdr[1] << 8 | hdr[2];
    if (rlen > max ||
        (rlen && qemu_chr_fe_read_all(&s->chr, out, rlen) != (int)rlen)) {
        return 0xff;
    }
    *len = rlen;
    return hdr[0];
}

static int mq_sign(void *opaque, const uint8_t *challenge, size_t n,
                   uint8_t *sig, size_t max, size_t *len)
{
    Mhi2qMfiState *s = opaque;
    int st = mq_rpc(s, 'S', challenge, n, sig, max, len);

    return st == 0xff ? -1 : st;   /* 0 ok, 1..0xFE chip error code */
}

static int mq_cert(void *opaque, uint8_t *buf, size_t max, size_t *len)
{
    Mhi2qMfiState *s = opaque;

    return mq_rpc(s, 'C', NULL, 0, buf, max, len) ? -1 : 0;
}

static void mq_apply_nreset(Mhi2qMfiState *s)
{
    int level = s->nreset_level >= 0 ? s->nreset_level : s->nreset_pull;

    mfi_set_reset(s->core, level < 0 ? -1 : level == 0);
}

static void mq_nreset_in(void *opaque, int n, int level)
{
    Mhi2qMfiState *s = opaque;

    s->nreset_level = level < 0 ? -1 : !!level;
    mq_apply_nreset(s);
}

static int mq_event(I2CSlave *i2c, enum i2c_event event)
{
    Mhi2qMfiState *s = MHI2Q_MFI_COPROC(i2c);

    switch (event) {
    case I2C_START_SEND:
        return mfi_event(s->core, S2530_I2C_START_SEND);
    case I2C_START_RECV:
        return mfi_event(s->core, S2530_I2C_START_RECV);
    case I2C_FINISH:
        return mfi_event(s->core, S2530_I2C_FINISH);
    case I2C_NACK:
        return mfi_event(s->core, S2530_I2C_NACK);
    default:
        mq_bad(s, i2c->address, -1, "I2C event not modelled (async send)",
               mhi2q_usb_current_pc());
        return 1;
    }
}

static int mq_send(I2CSlave *i2c, uint8_t data)
{
    return mfi_send(MHI2Q_MFI_COPROC(i2c)->core, data);
}

static uint8_t mq_recv(I2CSlave *i2c)
{
    return mfi_recv(MHI2Q_MFI_COPROC(i2c)->core);
}

static bool mq_backend(Mhi2qMfiState *s, Error **errp)
{
    char name[32];
    size_t len;

    if (mq_rpc(s, 'H', NULL, 0, (uint8_t *)name, sizeof(name) - 1, &len)) {
        error_setg(errp, "%s: auth backend did not answer the profile query",
                   TYPE_MHI2Q_MFI_COPROC);
        return false;
    }
    name[len] = 0;
    if (strcmp(name, s->profile.name)) {
        error_setg(errp, "%s: auth backend serves profile '%s', device has '%s' "
                   "(profiles are not interchangeable)", TYPE_MHI2Q_MFI_COPROC,
                   name, s->profile.name);
        return false;
    }
    s->profile.opaque = s;
    s->profile.sign = mq_sign;
    s->profile.certificate = mq_cert;
    if (!mq_rpc(s, 'I', NULL, 0, s->rpc, sizeof(s->rpc), &len) && len == 8) {
        s->identity = (MfiIdentity){ s->rpc[0], s->rpc[1], s->rpc[2], s->rpc[3],
                                     { s->rpc[4], s->rpc[5], s->rpc[6], s->rpc[7] } };
        s->profile.identity = &s->identity;
    }
    warn_report("%s: DIAGNOSTIC auth backend connected (profile %s, identity %s): "
                "host-side keys, not the fitted MFi chip", TYPE_MHI2Q_MFI_COPROC,
                s->profile.name, s->profile.identity ? "from backend" : "UNKNOWN");
    return true;
}

static void mq_realize(DeviceState *dev, Error **errp)
{
    Mhi2qMfiState *s = MHI2Q_MFI_COPROC(dev);
    I2CSlave *i2c = I2C_SLAVE(dev);
    const MfiCryptoProfile *p = NULL;
    MfiOps ops = { .opaque = s, .now_ns = mq_now, .guest_pc = mq_pc, .bad_access = mq_bad };

    if (i2c->address == 0 || i2c->address > 0x77) {
        error_setg(errp, "%s: address 0x%02x is not a 7-bit slave address",
                   TYPE_MHI2Q_MFI_COPROC, i2c->address);
        return;
    }
    if (s->nreset_pull < -1 || s->nreset_pull > 1) {
        error_setg(errp, "%s: nreset-pull must be -1 (UNKNOWN), 0 or 1",
                   TYPE_MHI2Q_MFI_COPROC);
        return;
    }
    if (s->profile_name && !strcmp(s->profile_name, "2.0c")) {
        p = &mfi_profile_2_0c;
    } else if (s->profile_name && !strcmp(s->profile_name, "3.0")) {
        p = &mfi_profile_3_0;
    } else if (s->profile_name && *s->profile_name) {
        error_setg(errp, "%s: profile '%s' unknown (2.0c or 3.0)",
                   TYPE_MHI2Q_MFI_COPROC, s->profile_name);
        return;
    }
    if (qemu_chr_fe_backend_connected(&s->chr) && !p) {
        error_setg(errp, "%s: auth-chardev needs an explicit profile",
                   TYPE_MHI2Q_MFI_COPROC);
        return;
    }
    if (p) {
        s->profile = *p;
        s->profile.sign_ns = s->sign_ns;
        s->profile.ready_ns = s->ready_ns;
        if (s->sign_ns > INT64_MAX || s->ready_ns > INT64_MAX) {
            error_setg(errp, "%s: sign-ns/ready-ns out of range", TYPE_MHI2Q_MFI_COPROC);
            return;
        }
        if (qemu_chr_fe_backend_connected(&s->chr) && !mq_backend(s, errp)) {
            return;
        }
    }
    if (s->identity_hex && *s->identity_hex) {
        uint8_t id[8];
        const char *h = s->identity_hex;
        unsigned n = 0;

        if (!p || s->profile.identity) {
            error_setg(errp, "%s: identity needs an explicit profile and no "
                       "backend identity", TYPE_MHI2Q_MFI_COPROC);
            return;
        }
        for (; n < 8 && g_ascii_isxdigit(h[0]) && g_ascii_isxdigit(h[1]); n++, h += 2) {
            id[n] = g_ascii_xdigit_value(h[0]) << 4 | g_ascii_xdigit_value(h[1]);
        }
        if (n != 8 || *h) {
            error_setg(errp, "%s: identity must be 16 hex digits (registers "
                       "0x00..0x03 and the 4 bytes of 0x04)", TYPE_MHI2Q_MFI_COPROC);
            return;
        }
        s->identity = (MfiIdentity){ id[0], id[1], id[2], id[3],
                                     { id[4], id[5], id[6], id[7] } };
        s->profile.identity = &s->identity;
        warn_report("MHI2Q_MFI_IDENTITY_INPUT caller-supplied chip identity "
                    "(labelled, not read from the fitted chip): profile %s "
                    "device-version=0x%02x firmware-version=0x%02x protocol=%u.%u "
                    "device-id=%02x%02x%02x%02x", s->profile.name, id[0], id[1],
                    id[2], id[3], id[4], id[5], id[6], id[7]);
    }
    s->core = mfi_new(i2c->address, p ? &s->profile : NULL, &ops);
    if (!s->core) {
        error_setg(errp, "%s: invalid profile", TYPE_MHI2Q_MFI_COPROC);
        return;
    }
    s->nreset_level = -1;
    mq_apply_nreset(s);
}

/* Module power cycle / system reset: everything inside the chip is lost,
 * then the pin decides (the bridge re-reports its lines on POWER_ON). */
static void mq_reset(DeviceState *dev)
{
    Mhi2qMfiState *s = MHI2Q_MFI_COPROC(dev);

    if (s->core) {
        mfi_set_reset(s->core, 1);
        mq_apply_nreset(s);
    }
}

static void mq_init(Object *obj)
{
    qdev_init_gpio_in_named(DEVICE(obj), mq_nreset_in, "nreset", 1);
}

static Property mq_props[] = {
    DEFINE_PROP_STRING("profile", Mhi2qMfiState, profile_name),
    DEFINE_PROP_STRING("identity", Mhi2qMfiState, identity_hex),
    DEFINE_PROP_CHR("auth-chardev", Mhi2qMfiState, chr),
    DEFINE_PROP_INT32("nreset-pull", Mhi2qMfiState, nreset_pull, -1),
    DEFINE_PROP_UINT64("sign-ns", Mhi2qMfiState, sign_ns, 0),
    DEFINE_PROP_UINT64("ready-ns", Mhi2qMfiState, ready_ns, 0),
    DEFINE_PROP_BOOL("strict", Mhi2qMfiState, strict, true),
    DEFINE_PROP_END_OF_LIST(),
};

static const VMStateDescription mq_vmstate = {
    .name = TYPE_MHI2Q_MFI_COPROC,
    .unmigratable = 1,
};

static void mq_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);

    dc->realize = mq_realize;
    dc->reset = mq_reset;
    dc->vmsd = &mq_vmstate;
    dc->desc = "MHI2Q MFi authentication coprocessor register slave (W33)";
    device_class_set_props(dc, mq_props);
    sc->event = mq_event;
    sc->send = mq_send;
    sc->recv = mq_recv;
}

static const TypeInfo mq_info = {
    .name = TYPE_MHI2Q_MFI_COPROC,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(Mhi2qMfiState),
    .instance_init = mq_init,
    .class_init = mq_class_init,
};

static void mq_register(void)
{
    type_register_static(&mq_info);
}

type_init(mq_register)
