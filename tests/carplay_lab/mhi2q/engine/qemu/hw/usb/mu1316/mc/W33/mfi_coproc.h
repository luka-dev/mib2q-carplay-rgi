/* SPDX-License-Identifier: GPL-2.0-or-later
 * Standalone core (no QEMU headers) of the MFi authentication coprocessor
 * I2C slave at 0x11 behind the 0424:2530 bridge (smsc2530_i2c.h).
 *
 * Register blocks and the order the factory clients use them are EXTRACTED
 * (mfi_coproc_registers.h).  Chip-internal behaviour that the firmware does
 * not show is RECONSTRUCTED or ASSUME and listed in
 * docs/work-notes/W33/findings.md section "h2".
 *
 * No cryptography here.  Identity bytes, certificate and signatures come only
 * from an external MfiCryptoProfile backend.  Without one (the default)
 * every register select is NACKed and reported through ops->bad_access.
 *
 * Visible failures (bad_access) instead of invented answers:
 *   - select of a register outside the profile's map, data byte to a read-only
 *     register or past a block end, any access but the 0x10 poll while busy:
 *     the byte is NACKed;
 *   - 0x10 <- other than 0x01, or 0x01 without backend / with inconsistent
 *     challenge length: NACKed;
 *   - partial write of a 2-byte length register: discarded at STOP;
 *   - read of a value that is unknown (no identity, no certificate, length
 *     never written, stale signature, past the map end): 0xFF.
 * Legitimate bus NACKs without report: address while nRESET is asserted or
 * before profile->ready_ns elapsed after release.  An unknown nRESET level
 * NACKs with a report.
 */
#ifndef MHI2Q_MFI_COPROC_H
#define MHI2Q_MFI_COPROC_H

#include <stddef.h>
#include <stdint.h>

#include "smsc2530_i2c.h"   /* S2530I2CEvent */

#define MFI_MAX_BLOCK 256
#define MFI_MAX_CERT_PAGES 16

typedef struct MfiIdentity {
    uint8_t device_version, firmware_version, protocol_major, protocol_minor;
    uint8_t device_id[4];
} MfiIdentity;

typedef struct MfiCryptoProfile {
    const char *name;
    uint16_t challenge_max;   /* 0x21 block size */
    uint16_t signature_max;   /* 0x12 block size */
    uint16_t cert_pages;      /* 0x31 .. 0x31+cert_pages-1, 128 bytes each */
    int64_t sign_ns;          /* busy time after 0x10 <- 0x01 */
    int64_t ready_ns;         /* address NACK time after nRESET release */
    const MfiIdentity *identity;   /* NULL: 0x00..0x04 unknown */
    void *opaque;
    /* 0: signature in sig[0..*len); >0: chip error code for 0x05; <0: refused */
    int (*sign)(void *opaque, const uint8_t *challenge, size_t n,
                uint8_t *sig, size_t max, size_t *len);
    /* 0: certificate in buf[0..*len); <0: refused */
    int (*certificate)(void *opaque, uint8_t *buf, size_t max, size_t *len);
} MfiCryptoProfile;

/* Size descriptors only (secondary public MFi material, ASSUME until the
 * fitted chip revision is read through the guest path).  Copy, then add
 * timing, identity and backend. */
extern const MfiCryptoProfile mfi_profile_2_0c;   /* RSA-1024: 128/128, 10 pages */
extern const MfiCryptoProfile mfi_profile_3_0;    /* P-256: 32/64, 5 pages */

typedef struct MfiOps {
    void *opaque;
    int64_t (*now_ns)(void *opaque);
    uint64_t (*guest_pc)(void *opaque);
    void (*bad_access)(void *opaque, uint8_t addr7, int reg, const char *msg, uint64_t pc);
} MfiOps;

typedef struct MfiCoproc MfiCoproc;

/* profile may be NULL (default: refuse everything) */
MfiCoproc *mfi_new(uint8_t addr7, const MfiCryptoProfile *profile, const MfiOps *ops);
void mfi_free(MfiCoproc *m);
/* nRESET pin, active low: 1 asserted, 0 released, -1 level unknown (line
 * undriven and the board pull UNKNOWN: addressing NACKed and reported) */
void mfi_set_reset(MfiCoproc *m, int asserted);

/* S2530I2CSlave callbacks (opaque = MfiCoproc *) */
int mfi_event(void *opaque, S2530I2CEvent ev);
int mfi_send(void *opaque, uint8_t byte);
uint8_t mfi_recv(void *opaque);

#endif
