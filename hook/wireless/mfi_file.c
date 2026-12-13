/* File-backed MFi identity for the AirPlay side on hub-less head units.
 *
 * Stock MU1316 libairplay answers /auth-setup (MFi-SAP) through
 * APSMFiPlatform_CopyCertificate/CreateSignature, which need the USB-hub
 * coprocessor. When CP_MFI_CERT_FILE/CP_MFI_KEY_FILE select an imported
 * identity, this unit serves the file certificate and signs through the
 * shared file_mfi.c shim instead. Without those variables every entry
 * forwards to stock after one cheap flag check, so hub cars are unaffected.
 *
 * MFi 3.0 P-256 needs one remap: stock APSMFiSAP_Exchange was built for RSA
 * and hashes the 64-byte ephemeral/peer public-key pair with SHA-1, while
 * iOS verifies P-256 over SHA-256 of the same pair. The SHA1_*_compat
 * interposers capture 64-byte inputs (the lab technique proven in
 * tests/carplay_lab/mhi2q/airplay_log.c); a CreateSignature call whose
 * 20-byte digest matches a captured SAP hash is answered with the ECDSA of
 * the corresponding SHA-256. RSA file identities sign the 20-byte digest
 * directly, exactly like the chip. Unmatched digests fall through to stock.
 */
#define _GNU_SOURCE
#include "file_mfi.h"
#include "../framework/logging.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifndef HOOK_EXPORT
#define HOOK_EXPORT __attribute__((visibility("default")))
#endif

#define MFI_FILE_MAX_CERT 1280
#define MFI_FILE_MAX_KEY 2048
#define MFI_FILE_SHA1_SLOTS 8
#define MFI_FILE_REMAP_SLOTS 4

typedef int (*sha1_init_fn_t)(void *);
typedef int (*sha1_update_fn_t)(void *, const void *, size_t);
typedef int (*sha1_final_fn_t)(unsigned char *, void *);
typedef int (*mfi_sign_fn_t)(const void *, size_t, uint8_t **, size_t *);
typedef int (*mfi_cert_fn_t)(uint8_t **, size_t *);

static pthread_once_t mfi_file_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t mfi_file_lock = PTHREAD_MUTEX_INITIALIZER;
static int mfi_file_active;
static int mfi_file_key_type;
static uint8_t *mfi_file_cert;
static size_t mfi_file_cert_len;
static uint8_t *mfi_file_key;
static size_t mfi_file_key_len;

static sha1_init_fn_t real_sha1_init;
static sha1_update_fn_t real_sha1_update;
static sha1_final_fn_t real_sha1_final;
static mfi_sign_fn_t real_mfi_sign;
static mfi_cert_fn_t real_mfi_cert;

struct mfi_file_sha1 {
    void *ctx;
    uint8_t buf[64];
    size_t len;
    int overflow;
};

struct mfi_file_remap {
    uint8_t sha1[20];
    uint8_t sha256[32];
    int valid;
};

static struct mfi_file_sha1 mfi_file_slots[MFI_FILE_SHA1_SLOTS];
static unsigned mfi_file_evict_next;
static struct mfi_file_remap mfi_file_remaps[MFI_FILE_REMAP_SLOTS];
static unsigned mfi_file_remap_next;

/* WARN so the status survives a normal drive without the verbose marker. */
DEFINE_LOG_MODULE(MFI_FILE);

static void mfi_file_wipe(void *ptr, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len--)
        *p++ = 0;
}

/* Stock lookup: RTLD_NEXT in production. Host tests built with
 * -DMFI_FILE_TEST_STOCK_LIB may point MFI_FILE_STOCK_LIB at a fake stock
 * shared object once during pthread_once init. */
static void mfi_file_resolve_stock(void)
{
    void *stock = RTLD_NEXT;
#ifdef MFI_FILE_TEST_STOCK_LIB
    const char *path = getenv("MFI_FILE_STOCK_LIB");
    if (path && path[0]) {
        void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (lib)
            stock = lib;
    }
#endif
    real_sha1_init = (sha1_init_fn_t)dlsym(stock, "SHA1_Init_compat");
    real_sha1_update = (sha1_update_fn_t)dlsym(stock, "SHA1_Update_compat");
    real_sha1_final = (sha1_final_fn_t)dlsym(stock, "SHA1_Final_compat");
    real_mfi_sign = (mfi_sign_fn_t)dlsym(stock, "APSMFiPlatform_CreateSignature");
    real_mfi_cert = (mfi_cert_fn_t)dlsym(stock, "APSMFiPlatform_CopyCertificate");
#ifdef MFI_FILE_TEST_STOCK_LIB
    if (stock != RTLD_NEXT) {
        if (!real_sha1_init)
            real_sha1_init = (sha1_init_fn_t)dlsym(RTLD_NEXT, "SHA1_Init_compat");
        if (!real_sha1_update)
            real_sha1_update = (sha1_update_fn_t)dlsym(RTLD_NEXT, "SHA1_Update_compat");
        if (!real_sha1_final)
            real_sha1_final = (sha1_final_fn_t)dlsym(RTLD_NEXT, "SHA1_Final_compat");
        if (!real_mfi_sign)
            real_mfi_sign = (mfi_sign_fn_t)dlsym(RTLD_NEXT, "APSMFiPlatform_CreateSignature");
        if (!real_mfi_cert)
            real_mfi_cert = (mfi_cert_fn_t)dlsym(RTLD_NEXT, "APSMFiPlatform_CopyCertificate");
    }
#endif
}

/* --- One-time identity load --- */

static uint8_t *mfi_file_read(const char *path, size_t cap, size_t *length)
{
    struct stat st;
    FILE *file;
    uint8_t *data;
    size_t size, got;
    *length = 0;
    file = fopen(path, "rb");
    if (!file)
        return NULL;
    if (fstat(fileno(file), &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size <= 0 || (uint64_t)st.st_size > (uint64_t)cap) {
        fclose(file);
        return NULL;
    }
    size = (size_t)st.st_size;
    data = malloc(size);
    if (!data) {
        fclose(file);
        return NULL;
    }
    got = fread(data, 1, size, file);
    fclose(file);
    if (got != size) {
        mfi_file_wipe(data, size);
        free(data);
        return NULL;
    }
    *length = size;
    return data;
}

static void mfi_file_init(void)
{
    const char *cert_path = getenv("CP_MFI_CERT_FILE");
    const char *key_path = getenv("CP_MFI_KEY_FILE");
    int has_cert = cert_path && cert_path[0];
    int has_key = key_path && key_path[0];
    uint8_t *cert = NULL, *key = NULL;
    size_t cert_len = 0, key_len = 0;
    int key_type;
    mfi_file_resolve_stock();
    if (!has_cert && !has_key)
        return;
    if (!has_cert || !has_key) {
        LOG_WARN(LOG_MODULE, "only one of CP_MFI_CERT_FILE/CP_MFI_KEY_FILE set; stock MFi kept");
        return;
    }
    cert = mfi_file_read(cert_path, MFI_FILE_MAX_CERT, &cert_len);
    key = mfi_file_read(key_path, MFI_FILE_MAX_KEY, &key_len);
    if (!cert || !key) {
        LOG_WARN(LOG_MODULE, "file identity unreadable; stock MFi kept");
        goto fail;
    }
    key_type = file_mfi_key_type(key, (unsigned)key_len);
    if (key_type != FILE_MFI_RSA &&
        key_type != FILE_MFI_EC_P256) {
        LOG_WARN(LOG_MODULE, "file identity key rejected; stock MFi kept");
        goto fail;
    }
    if (file_mfi_match(cert, (unsigned)cert_len, key, (unsigned)key_len) != 1) {
        LOG_WARN(LOG_MODULE, "file identity mismatch; stock MFi kept");
        goto fail;
    }
    mfi_file_cert = cert;
    mfi_file_cert_len = cert_len;
    mfi_file_key = key;
    mfi_file_key_len = key_len;
    mfi_file_key_type = key_type;
    mfi_file_active = 1;
    LOG_WARN(LOG_MODULE, "file identity active (%s, cert %luB)",
             mfi_file_key_type == FILE_MFI_RSA ? "rsa" : "ec-p256",
             (unsigned long)cert_len);
    return;
fail:
    if (key) {
        mfi_file_wipe(key, key_len);
        free(key);
    }
    free(cert);
}

static void mfi_file_ensure(void)
{
    pthread_once(&mfi_file_once, mfi_file_init);
}

static int mfi_file_needs_sha1_remap(void)
{
    return mfi_file_active && mfi_file_key_type == FILE_MFI_EC_P256;
}

/* --- SHA1 capture for the P-256 SAP remap --- */

HOOK_EXPORT int SHA1_Init_compat(void *ctx)
{
    int slot = -1, free_slot = -1, i;
    mfi_file_ensure();
    if (mfi_file_needs_sha1_remap() && ctx) {
        pthread_mutex_lock(&mfi_file_lock);
        for (i = 0; i < MFI_FILE_SHA1_SLOTS; i++) {
            if (mfi_file_slots[i].ctx == ctx) {
                slot = i;
                break;
            }
            if (free_slot < 0 && mfi_file_slots[i].ctx == NULL)
                free_slot = i;
        }
        if (slot < 0) {
            if (free_slot >= 0) {
                slot = free_slot;
            } else {
                slot = (int)(mfi_file_evict_next % MFI_FILE_SHA1_SLOTS);
                mfi_file_evict_next++;
            }
        }
        mfi_file_wipe(mfi_file_slots[slot].buf, sizeof(mfi_file_slots[slot].buf));
        mfi_file_slots[slot].ctx = ctx;
        mfi_file_slots[slot].len = 0;
        mfi_file_slots[slot].overflow = 0;
        pthread_mutex_unlock(&mfi_file_lock);
    }
    return real_sha1_init ? real_sha1_init(ctx) : -1;
}

HOOK_EXPORT int SHA1_Update_compat(void *ctx, const void *data, size_t len)
{
    int i;
    mfi_file_ensure();
    if (mfi_file_needs_sha1_remap() && ctx) {
        pthread_mutex_lock(&mfi_file_lock);
        for (i = 0; i < MFI_FILE_SHA1_SLOTS; i++) {
            if (mfi_file_slots[i].ctx == ctx) {
                if (!mfi_file_slots[i].overflow &&
                    len <= sizeof(mfi_file_slots[i].buf) - mfi_file_slots[i].len) {
                    if (len > 0) {
                        if (data) {
                            memcpy(mfi_file_slots[i].buf + mfi_file_slots[i].len, data, len);
                            mfi_file_slots[i].len += len;
                        } else {
                            mfi_file_slots[i].overflow = 1;
                        }
                    }
                } else {
                    mfi_file_slots[i].overflow = 1;
                }
                break;
            }
        }
        pthread_mutex_unlock(&mfi_file_lock);
    }
    return real_sha1_update ? real_sha1_update(ctx, data, len) : -1;
}

static void mfi_file_record_remap(const void *msg, size_t msg_len, const uint8_t sha1[20])
{
    uint8_t sha256[32];
    if (!msg || !sha1 || (msg_len != 32 && msg_len != 64))
        return;
    if (file_mfi_sha256((const uint8_t *)msg, msg_len, sha256) == 0) {
        unsigned idx;
        pthread_mutex_lock(&mfi_file_lock);
        idx = mfi_file_remap_next % MFI_FILE_REMAP_SLOTS;
        mfi_file_remap_next++;
        memcpy(mfi_file_remaps[idx].sha1, sha1, 20);
        memcpy(mfi_file_remaps[idx].sha256, sha256, 32);
        mfi_file_remaps[idx].valid = 1;
        pthread_mutex_unlock(&mfi_file_lock);
    }
    mfi_file_wipe(sha256, sizeof(sha256));
}

HOOK_EXPORT int SHA1_Final_compat(unsigned char *md, void *ctx)
{
    int rc, i;
    int captured = 0;
    uint8_t pair[64];
    mfi_file_ensure();
    rc = real_sha1_final ? real_sha1_final(md, ctx) : -1;
    if (mfi_file_needs_sha1_remap() && ctx) {
        pthread_mutex_lock(&mfi_file_lock);
        for (i = 0; i < MFI_FILE_SHA1_SLOTS; i++) {
            if (mfi_file_slots[i].ctx == ctx) {
                /* Apple CoreUtils SHA1_Final_compat in libairplay.so returns
                 * 0 (kNoErr) on success, unlike OpenSSL's SHA1_Final (1). */
                if (real_sha1_final && rc == 0 && md && !mfi_file_slots[i].overflow &&
                    mfi_file_slots[i].len == 64) {
                    memcpy(pair, mfi_file_slots[i].buf, 64);
                    captured = 1;
                }
                mfi_file_wipe(mfi_file_slots[i].buf, sizeof(mfi_file_slots[i].buf));
                mfi_file_slots[i].ctx = NULL;
                mfi_file_slots[i].len = 0;
                mfi_file_slots[i].overflow = 0;
                break;
            }
        }
        pthread_mutex_unlock(&mfi_file_lock);
        if (captured) {
            mfi_file_record_remap(pair, sizeof(pair), md);
            mfi_file_wipe(pair, sizeof(pair));
        }
    }
    return rc;
}

/* --- Stock MFi seam --- */

static int mfi_file_sign_ecdsa_alloc(const uint8_t digest32[32],
                                     uint8_t **outSigPtr, size_t *outSigLen)
{
    uint8_t raw[64];
    uint8_t *sig;
    int rc = file_mfi_sign_ecdsa_raw(mfi_file_key,
                                          (unsigned)mfi_file_key_len, digest32, raw);
    if (rc != 0) {
        mfi_file_wipe(raw, sizeof(raw));
        return -1;
    }
    sig = malloc(64);
    if (!sig) {
        mfi_file_wipe(raw, sizeof(raw));
        return -1;
    }
    memcpy(sig, raw, 64);
    mfi_file_wipe(raw, sizeof(raw));
    *outSigPtr = sig;
    *outSigLen = 64;
    return 0;
}

HOOK_EXPORT int APSMFiPlatform_CreateSignature(const void *inDigestPtr, size_t inDigestLen,
                                               uint8_t **outSigPtr, size_t *outSigLen)
{
    uint8_t digest32[32];
    uint8_t *sig;
    mfi_file_ensure();
    if (mfi_file_active && inDigestPtr && outSigPtr && outSigLen) {
        if (mfi_file_key_type == FILE_MFI_RSA && inDigestLen == 20) {
            unsigned sig_len = 0;
            *outSigPtr = NULL;
            *outSigLen = 0;
            sig = malloc(128);
            if (!sig)
                return -1;
            if (file_mfi_sign_rsa(mfi_file_key, (unsigned)mfi_file_key_len,
                                       inDigestPtr, sig, &sig_len) != 0 ||
                sig_len != 128) {
                mfi_file_wipe(sig, 128);
                free(sig);
                return -1;
            }
            *outSigPtr = sig;
            *outSigLen = 128;
            return 0;
        }
        if (mfi_file_key_type == FILE_MFI_EC_P256 && inDigestLen == 32) {
            *outSigPtr = NULL;
            *outSigLen = 0;
            return mfi_file_sign_ecdsa_alloc(inDigestPtr, outSigPtr, outSigLen);
        }
        if (mfi_file_key_type == FILE_MFI_EC_P256 && inDigestLen == 20) {
            int matched = 0, i;
            pthread_mutex_lock(&mfi_file_lock);
            for (i = 0; i < MFI_FILE_REMAP_SLOTS; i++) {
                if (mfi_file_remaps[i].valid &&
                    memcmp(inDigestPtr, mfi_file_remaps[i].sha1, 20) == 0) {
                    memcpy(digest32, mfi_file_remaps[i].sha256, 32);
                    mfi_file_wipe(&mfi_file_remaps[i], sizeof(mfi_file_remaps[i]));
                    matched = 1;
                    break;
                }
            }
            pthread_mutex_unlock(&mfi_file_lock);
            if (matched) {
                int rc;
                *outSigPtr = NULL;
                *outSigLen = 0;
                rc = mfi_file_sign_ecdsa_alloc(digest32, outSigPtr, outSigLen);
                mfi_file_wipe(digest32, sizeof(digest32));
                return rc;
            }
            /* Not a captured SAP hash: fall through to stock. */
        }
    }
    return real_mfi_sign ? real_mfi_sign(inDigestPtr, inDigestLen, outSigPtr, outSigLen) : -1;
}

HOOK_EXPORT int APSMFiPlatform_CopyCertificate(uint8_t **outCertPtr, size_t *outCertLen)
{
    uint8_t *cert;
    mfi_file_ensure();
    if (mfi_file_active && outCertPtr && outCertLen) {
        *outCertPtr = NULL;
        *outCertLen = 0;
        cert = malloc(mfi_file_cert_len);
        if (!cert)
            return -1;
        memcpy(cert, mfi_file_cert, mfi_file_cert_len);
        *outCertPtr = cert;
        *outCertLen = mfi_file_cert_len;
        return 0;
    }
    return real_mfi_cert ? real_mfi_cert(outCertPtr, outCertLen) : -1;
}

/* --- Internal bridge for private AirPlay 280 MFi-Pair-Setup (mfi_stock.c) ---
 * Kept hidden (not exported in .dynsym); mfi_stock.c binds weakly so standalone
 * libwireless_pairing.a test harnesses still link without mfi_file.c. */

void cp_mfi_file_record_sha1(const void *data, size_t len, const uint8_t sha1[20])
{
    mfi_file_ensure();
    if (mfi_file_needs_sha1_remap() && data && sha1 && (len == 32 || len == 64))
        mfi_file_record_remap(data, len, sha1);
}

int cp_mfi_file_create_signature(const void *digest, size_t length,
                                 uint8_t **out, size_t *out_len)
{
    return APSMFiPlatform_CreateSignature(digest, length, out, out_len);
}

int cp_mfi_file_copy_certificate(uint8_t **out, size_t *out_len)
{
    return APSMFiPlatform_CopyCertificate(out, out_len);
}
