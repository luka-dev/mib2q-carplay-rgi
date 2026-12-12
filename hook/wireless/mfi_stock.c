/* Real signer for the private AirPlay 280 pairing archive (MFi-Pair-Setup M4).
 *
 * Inside libcarplay_hook.so the weak cp_mfi_file_* symbols bind to mfi_file.c,
 * which serves the imported file MFi identity on hub-less units (including the
 * SHA-1 -> SHA-256 remap for EC P-256 MFi 3.0) and forwards directly to stock
 * libairplay.so (/dev/i2c8) when file MFi is inactive. Standalone harnesses
 * that link libwireless_pairing.a without mfi_file.c fall back to RTLD_NEXT. */
#define _GNU_SOURCE
#include <stddef.h>
#include <stdint.h>
#include <dlfcn.h>
#include <errno.h>

extern unsigned char *SHA1_compat(const void *inData, size_t inLen, unsigned char *outDigest);
extern void cp_mfi_file_record_sha1(const void *data, size_t len, const uint8_t sha1[20]) __attribute__((weak));
extern int cp_mfi_file_create_signature(const void *digest, size_t length, uint8_t **out, size_t *out_len) __attribute__((weak));
extern int cp_mfi_file_copy_certificate(uint8_t **out, size_t *out_len) __attribute__((weak));

/* PairingUtils.c's MFi-Pair-Setup M4 SHA1(msg, 32, digest) call is redirected
 * here by build_pairing.py so EC P-256 file identities can sign SHA-256(msg),
 * matching CoreUtils _MFiPlatform_VerifySignatureEx on iOS. */
unsigned char *mfi_pair_sha1(const void *inData, size_t inLen, unsigned char *outDigest)
{
    unsigned char *result = SHA1_compat(inData, inLen, outDigest);
    if (result && inData && inLen == 32 && cp_mfi_file_record_sha1)
        cp_mfi_file_record_sha1(inData, inLen, result);
    return result;
}

int MFiPlatform_CreateSignature(const void *digest, size_t length, uint8_t **out, size_t *out_len)
{
    typedef int (*sign_fn)(const void *, size_t, uint8_t **, size_t *);
    if (!out || !out_len || !digest || length != 20) return EINVAL;
    *out = NULL; *out_len = 0;
    if (cp_mfi_file_create_signature)
        return cp_mfi_file_create_signature(digest, length, out, out_len);
    sign_fn fn = (sign_fn)dlsym(RTLD_NEXT, "APSMFiPlatform_CreateSignature");
    return fn ? fn(digest, length, out, out_len) : ENOSYS;
}

int MFiPlatform_CopyCertificate(uint8_t **out, size_t *out_len)
{
    typedef int (*copy_fn)(uint8_t **, size_t *);
    if (!out || !out_len) return EINVAL;
    *out = NULL; *out_len = 0;
    if (cp_mfi_file_copy_certificate)
        return cp_mfi_file_copy_certificate(out, out_len);
    copy_fn fn = (copy_fn)dlsym(RTLD_NEXT, "APSMFiPlatform_CopyCertificate");
    return fn ? fn(out, out_len) : ENOSYS;
}
