/* Fake stock MFi platform and SHA1 compat layer for file_mfi_hook_test.
 * Built as its own shared object so the preloaded mfi_file.so interposes
 * calls from the test binary; its RTLD_NEXT lookups land here.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/sha.h>

int fake_sha1_calls;
int fake_sign_calls;
int fake_cert_calls;

/* Match real MU1316/MU1003/MU1017 libairplay.so CoreUtils ABI:
 * SHA1_{Init,Update,Final}_compat return 0 (kNoErr) on success. */
int SHA1_Init_compat(void *ctx)
{
    fake_sha1_calls++;
    return SHA1_Init(ctx) == 1 ? 0 : -1;
}

int SHA1_Update_compat(void *ctx, const void *data, size_t len)
{
    fake_sha1_calls++;
    return SHA1_Update(ctx, data, len) == 1 ? 0 : -1;
}

int SHA1_Final_compat(unsigned char *md, void *ctx)
{
    fake_sha1_calls++;
    return SHA1_Final(md, ctx) == 1 ? 0 : -1;
}

int APSMFiPlatform_CreateSignature(const void *digest, size_t length,
                                   uint8_t **out, size_t *out_len)
{
    (void)digest;
    (void)length;
    fake_sign_calls++;
    /* Canned marker: any passthrough is distinguishable from file output. */
    *out = malloc(4);
    if (!*out)
        return -1;
    memcpy(*out, "STK", 4);
    *out_len = 4;
    return 7;
}

int APSMFiPlatform_CopyCertificate(uint8_t **out, size_t *out_len)
{
    fake_cert_calls++;
    *out = malloc(6);
    if (!*out)
        return -1;
    memcpy(*out, "STKCER", 6);
    *out_len = 6;
    return 7;
}
