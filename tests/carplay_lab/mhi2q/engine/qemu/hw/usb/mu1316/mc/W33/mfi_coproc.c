/* SPDX-License-Identifier: GPL-2.0-or-later
 * MFi coprocessor I2C register slave core.  See mfi_coproc.h.
 */
#include "mfi_coproc.h"
#include "mfi_coproc_registers.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const MfiCryptoProfile mfi_profile_2_0c = {
    .name = "2.0C-rsa1024", .challenge_max = 128, .signature_max = 128, .cert_pages = 10,
};
const MfiCryptoProfile mfi_profile_3_0 = {
    .name = "3.0-p256", .challenge_max = 32, .signature_max = 64, .cert_pages = 5,
};

enum { R = 1, W = 2 };

struct MfiCoproc {
    uint8_t addr7;
    bool have_profile;
    MfiCryptoProfile p;
    MfiOps ops;

    bool in_reset;
    bool reset_unknown;  /* nRESET level not known (undriven, board pull UNKNOWN) */
    int64_t ready_at;

    /* transaction */
    bool sending;        /* START_SEND seen, bytes go to wreg */
    bool selected;       /* register byte of this write consumed */
    int reg;             /* read/write pointer, -1 none */
    unsigned off;
    unsigned wcount;
    uint8_t wbuf[MFI_MAX_BLOCK];
    bool start_pending;  /* 0x10 <- 0x01 accepted, starts at STOP */

    /* registers; *_known false = value unknown */
    uint8_t status, error;
    uint16_t chal_len, sig_len;
    bool chal_len_known, sig_len_known;
    uint8_t chal[MFI_MAX_BLOCK];
    unsigned chal_written;
    uint8_t sig[MFI_MAX_BLOCK];
    size_t sig_n;
    bool sig_valid;
    bool busy;
    int64_t done_at;
    int rc;
    size_t rc_len;
    uint8_t rc_sig[MFI_MAX_BLOCK];
    uint8_t cert[MFI_MAX_CERT_PAGES * MFI_CERT_PAGE];
    size_t cert_n;
    int cert_state;      /* 0 not fetched, 1 ok, -1 refused */
};

static void bad(MfiCoproc *m, int reg, const char *fmt, ...)
{
    char msg[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    uint64_t pc = m->ops.guest_pc ? m->ops.guest_pc(m->ops.opaque) : 0;
    if (m->ops.bad_access) {
        m->ops.bad_access(m->ops.opaque, m->addr7, reg, msg, pc);
    }
}

static int64_t now(MfiCoproc *m)
{
    return m->ops.now_ns(m->ops.opaque);
}

/* block size and access of a register in this profile, 0 if absent */
static unsigned reg_size(MfiCoproc *m, int reg, int *acc)
{
    *acc = R;
    if (!m->have_profile || reg < 0) {
        return 0;
    }
    switch (reg) {
    case MFI_REG_DEVICE_VERSION: case MFI_REG_FIRMWARE_VERSION:
    case MFI_REG_PROTOCOL_MAJOR: case MFI_REG_PROTOCOL_MINOR:
    case MFI_REG_ERROR_CODE:
        return 1;
    case MFI_REG_DEVICE_ID:
        return 4;
    case MFI_REG_STATUS_COMMAND:
        *acc = R | W;
        return 1;
    case MFI_REG_SIGNATURE_LENGTH:
        *acc = R | W;
        return 2;
    case MFI_REG_CHALLENGE_LENGTH:
        *acc = R | W;
        return 2 + m->p.challenge_max;
    case MFI_REG_SIGNATURE_DATA:
        return m->p.signature_max;
    case MFI_REG_CHALLENGE_DATA:
        *acc = W;
        return m->p.challenge_max;
    case MFI_REG_CERT_LENGTH:
        return 2;
    }
    if (reg >= MFI_REG_CERT_DATA && reg < MFI_REG_CERT_DATA + m->p.cert_pages) {
        return MFI_CERT_PAGE;
    }
    return 0;
}

static void power_on_state(MfiCoproc *m)
{
    m->sending = m->selected = m->start_pending = m->busy = m->sig_valid = false;
    m->reg = -1;   /* ASSUME: pointer after reset unknown, a select is required */
    m->off = m->wcount = m->chal_written = 0;
    m->status = MFI_STATUS_NO_RESULT;   /* RECONSTRUCTED */
    m->error = 0;                       /* RECONSTRUCTED: no error */
    m->chal_len_known = m->sig_len_known = false;
    m->cert_state = 0;
}

MfiCoproc *mfi_new(uint8_t addr7, const MfiCryptoProfile *profile, const MfiOps *ops)
{
    if (!ops->now_ns || addr7 > 0x7f || (profile && (profile->challenge_max > MFI_MAX_BLOCK ||
        profile->signature_max > MFI_MAX_BLOCK || profile->cert_pages > MFI_MAX_CERT_PAGES ||
        !profile->challenge_max || !profile->signature_max || !profile->cert_pages ||
        profile->sign_ns < 0 || profile->ready_ns < 0))) {
        return NULL;
    }
    MfiCoproc *m = calloc(1, sizeof(*m));
    if (!m) {
        return NULL;
    }
    m->addr7 = addr7;
    m->ops = *ops;
    if (profile) {
        m->p = *profile;
        m->have_profile = true;
    }
    power_on_state(m);
    m->ready_at = now(m) + (profile ? profile->ready_ns : 0);
    return m;
}

void mfi_free(MfiCoproc *m)
{
    free(m);
}

void mfi_set_reset(MfiCoproc *m, int asserted)
{
    if (asserted) {
        /* asserted, or unknown: the chip may have been reset, keep nothing */
        m->in_reset = asserted > 0;
        m->reset_unknown = asserted < 0;
        power_on_state(m);
    } else if (m->in_reset || m->reset_unknown) {
        m->in_reset = m->reset_unknown = false;
        m->ready_at = now(m) + m->p.ready_ns;
    }
}

static void complete(MfiCoproc *m)
{
    if (!m->busy || now(m) < m->done_at) {
        return;
    }
    m->busy = false;
    if (m->rc == 0) {
        memcpy(m->sig, m->rc_sig, m->rc_len);
        m->sig_n = m->rc_len;
        m->sig_len = (uint16_t)m->rc_len;
        m->sig_len_known = m->sig_valid = true;
        m->status = MFI_STATUS_SIGN_OK;
        m->error = 0;
    } else {
        m->status = MFI_STATUS_ERROR;   /* RECONSTRUCTED: bit7 error flag */
        m->error = (uint8_t)m->rc;      /* backend-provided chip error code */
    }
}

static void commit_write(MfiCoproc *m)
{
    if (!m->sending || !m->selected || !m->wcount) {
        return;
    }
    switch (m->reg) {
    case MFI_REG_SIGNATURE_LENGTH:
        if (m->wcount != 2) {
            bad(m, m->reg, "partial write: %u of 2 length bytes, discarded", m->wcount);
            break;
        }
        m->sig_len = (uint16_t)(m->wbuf[0] << 8 | m->wbuf[1]);
        m->sig_len_known = true;   /* host request; chip rewrites on success */
        break;
    case MFI_REG_CHALLENGE_LENGTH:
        if (m->wcount < 2) {
            bad(m, m->reg, "partial write: %u of 2 length bytes, discarded", m->wcount);
            break;
        }
        m->chal_len = (uint16_t)(m->wbuf[0] << 8 | m->wbuf[1]);
        m->chal_len_known = true;
        if (m->wcount > 2) {
            /* Apple libairplay writes [0x20, len_hi, len_lo, challenge...] in one I2C SEND. */
            memcpy(m->chal, m->wbuf + 2, m->wcount - 2);
            m->chal_written = m->wcount - 2;
        }
        break;
    case MFI_REG_CHALLENGE_DATA:
        memcpy(m->chal, m->wbuf, m->wcount);
        m->chal_written = m->wcount;
        break;
    case MFI_REG_STATUS_COMMAND:
        if (m->start_pending) {
            m->start_pending = false;
            m->busy = true;
            m->sig_valid = false;
            m->status = MFI_STATUS_NO_RESULT;
            m->done_at = now(m) + m->p.sign_ns;
        }
        break;
    }
}

int mfi_event(void *opaque, S2530I2CEvent ev)
{
    MfiCoproc *m = opaque;
    if (ev == S2530_I2C_START_SEND || ev == S2530_I2C_START_RECV) {
        commit_write(m);   /* repeated START ends the previous write */
        m->sending = false;
        if (m->reset_unknown) {
            bad(m, -1, "nRESET level unknown (line undriven, board pull UNKNOWN): address NACKed");
            return 1;
        }
        if (m->in_reset || now(m) < m->ready_at) {
            return 1;
        }
        complete(m);
        m->sending = ev == S2530_I2C_START_SEND;
        m->selected = false;
        m->wcount = 0;
        return 0;
    }
    if (ev == S2530_I2C_FINISH) {
        commit_write(m);
        m->sending = false;
    }
    return 0;   /* master NACK after the last read byte: nothing to do */
}

static int start_check(MfiCoproc *m, uint8_t v)
{
    if (v != MFI_CMD_SIGN) {
        bad(m, MFI_REG_STATUS_COMMAND, "control value %#04x not modelled", v);
        return 1;
    }
    if (!m->p.sign) {
        bad(m, MFI_REG_STATUS_COMMAND, "no crypto backend in profile %s: sign refused",
            m->p.name ? m->p.name : "?");
        return 1;
    }
    if (!m->chal_len_known || !m->chal_len || m->chal_len != m->chal_written) {
        bad(m, MFI_REG_STATUS_COMMAND, "challenge length %s%u, %u bytes written: refused",
            m->chal_len_known ? "" : "unknown ", m->chal_len, m->chal_written);
        return 1;
    }
    size_t n = 0;
    int rc = m->p.sign(m->p.opaque, m->chal, m->chal_len, m->rc_sig, m->p.signature_max, &n);
    if (rc < 0 || (rc == 0 && (n == 0 || n > m->p.signature_max)) || rc > 0xff) {
        bad(m, MFI_REG_STATUS_COMMAND, "crypto backend refused (rc %d, len %zu)", rc, n);
        return 1;
    }
    m->rc = rc;
    m->rc_len = n;
    m->start_pending = true;
    return 0;
}

int mfi_send(void *opaque, uint8_t byte)
{
    MfiCoproc *m = opaque;
    int acc;
    if (m->in_reset || m->reset_unknown) {
        return 1;   /* chip held in reset mid-transfer */
    }
    if (!m->selected) {
        if (!reg_size(m, byte, &acc)) {
            bad(m, byte, m->have_profile ? "register not in map" : "no crypto profile: refused");
            return 1;
        }
        if (m->busy && byte != MFI_REG_STATUS_COMMAND) {
            bad(m, byte, "access while signature in progress (ASSUME refused)");
            return 1;
        }
        m->selected = true;
        m->reg = byte;
        m->off = 0;
        return 0;
    }
    unsigned size = reg_size(m, m->reg, &acc);
    if (!(acc & W) || m->wcount >= size || m->busy || m->start_pending) {
        bad(m, m->reg, !(acc & W) ? "write to read-only register" :
            m->wcount >= size ? "write past block end" : "write while busy");
        return 1;
    }
    if (m->reg == MFI_REG_STATUS_COMMAND && start_check(m, byte)) {
        return 1;
    }
    m->wbuf[m->wcount++] = byte;
    return 0;
}

static int read_byte(MfiCoproc *m, int reg, unsigned off, uint8_t *v)
{
    const MfiIdentity *id = m->p.identity;
    if (reg <= MFI_REG_DEVICE_ID) {
        if (!id) {
            return -1;
        }
        const uint8_t ver[4] = { id->device_version, id->firmware_version,
                                 id->protocol_major, id->protocol_minor };
        *v = reg < MFI_REG_DEVICE_ID ? ver[reg] : id->device_id[off];
        return 0;
    }
    switch (reg) {
    case MFI_REG_ERROR_CODE:
        *v = m->error;
        return 0;
    case MFI_REG_STATUS_COMMAND:
        *v = m->status;
        return 0;
    case MFI_REG_SIGNATURE_LENGTH:
        *v = (uint8_t)(off ? m->sig_len : m->sig_len >> 8);
        return m->sig_len_known ? 0 : -1;
    case MFI_REG_CHALLENGE_LENGTH:
        *v = (uint8_t)(off ? m->chal_len : m->chal_len >> 8);
        return m->chal_len_known ? 0 : -1;
    case MFI_REG_SIGNATURE_DATA:
        if (!m->sig_valid || off >= m->sig_n) {
            return -1;
        }
        *v = m->sig[off];
        return 0;
    }
    if (reg == MFI_REG_CERT_LENGTH || reg >= MFI_REG_CERT_DATA) {
        if (!m->cert_state) {
            m->cert_state = -1;
            if (m->p.certificate && !m->p.certificate(m->p.opaque, m->cert,
                    (size_t)m->p.cert_pages * MFI_CERT_PAGE, &m->cert_n) &&
                m->cert_n && m->cert_n <= (size_t)m->p.cert_pages * MFI_CERT_PAGE) {
                m->cert_state = 1;
            }
        }
        if (m->cert_state < 0) {
            return -1;
        }
        if (reg == MFI_REG_CERT_LENGTH) {
            *v = (uint8_t)(off ? m->cert_n : m->cert_n >> 8);
            return 0;
        }
        size_t i = (size_t)(reg - MFI_REG_CERT_DATA) * MFI_CERT_PAGE + off;
        if (i >= m->cert_n) {
            return -1;   /* padding of the last page is not known */
        }
        *v = m->cert[i];
        return 0;
    }
    return -1;   /* write-only (0x21) */
}

uint8_t mfi_recv(void *opaque)
{
    MfiCoproc *m = opaque;
    int acc;
    if (m->in_reset || m->reset_unknown) {
        return 0xff;   /* nobody drives SDA */
    }
    complete(m);
    unsigned size = reg_size(m, m->reg, &acc);
    uint8_t v = 0xff;
    if (m->busy && m->reg != MFI_REG_STATUS_COMMAND) {
        bad(m, m->reg, "read while signature in progress (ASSUME refused)");
        return v;
    }
    if (!size) {
        bad(m, m->reg, m->reg < 0 ? "read without register select" : "read past register map");
        return v;
    }
    if (!(acc & R) || read_byte(m, m->reg, m->off, &v)) {
        bad(m, m->reg, "read of unknown value (offset %u)", m->off);
        v = 0xff;
    }
    if (++m->off == size) {   /* RECONSTRUCTED: continue with the next block */
        m->reg = reg_size(m, m->reg + 1, &acc) ? m->reg + 1 : 0x100;
        m->off = 0;
    }
    return v;
}
