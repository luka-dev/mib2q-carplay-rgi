/* Functional test for hook/wireless/mfi_file.c, linked directly.
 *
 * The test binary links the interposer object; its stock lookups resolve to
 * the fake stock library through MFI_FILE_STOCK_LIB. Preload preemption
 * itself is the loader's job and is covered by name assertions on the
 * interposer object in run_tests.sh.
 *
 * Modes: ec-active and rsa-active (file variables set) and inactive (unset).
 * The shell generates the RSA pair; the EC pair is the pinned fixture.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/ec.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>
#include <openssl/x509.h>

/* --- Fake stock layer (MFI_FILE_STOCK_LIB target) --- */

extern int fake_sha1_calls;
extern int fake_sign_calls;
extern int fake_cert_calls;

int SHA1_Init_compat(void *ctx);
int SHA1_Update_compat(void *ctx, const void *data, size_t len);
int SHA1_Final_compat(unsigned char *md, void *ctx);
int APSMFiPlatform_CreateSignature(const void *digest, size_t length,
                                   uint8_t **out, size_t *out_len);
int APSMFiPlatform_CopyCertificate(uint8_t **out, size_t *out_len);
void cp_mfi_file_record_sha1(const void *data, size_t len, const uint8_t sha1[20]);
int cp_mfi_file_create_signature(const void *digest, size_t length,
                                 uint8_t **out, size_t *out_len);
int cp_mfi_file_copy_certificate(uint8_t **out, size_t *out_len);

/* --- Test helpers (linked libcrypto verifies independently) --- */

static uint8_t *read_file(const char *path, size_t *length)
{
    FILE *file = fopen(path, "rb");
    uint8_t *data;
    size_t got;
    long size;
    assert(file);
    assert(fseek(file, 0, SEEK_END) == 0);
    size = ftell(file);
    assert(size > 0);
    assert(fseek(file, 0, SEEK_SET) == 0);
    data = malloc((size_t)size);
    assert(data);
    got = fread(data, 1, (size_t)size, file);
    assert(got == (size_t)size);
    fclose(file);
    *length = (size_t)size;
    return data;
}

static int raw_to_der(const uint8_t raw[64], uint8_t *der, size_t *der_len)
{
    uint8_t body[72];
    size_t at = 0, part;
    for (part = 0; part < 2; part++) {
        const uint8_t *value = raw + part * 32;
        size_t start = 0, length;
        int pad;
        while (start < 32 && value[start] == 0)
            start++;
        assert(start < 32);
        value += start;
        length = 32 - start;
        pad = (value[0] & 0x80) != 0;
        assert(at + 2 + length + (size_t)pad <= sizeof(body));
        body[at++] = 0x02;
        body[at++] = (uint8_t)(length + (size_t)pad);
        if (pad)
            body[at++] = 0;
        memcpy(body + at, value, length);
        at += length;
    }
    der[0] = 0x30;
    der[1] = (uint8_t)at;
    memcpy(der + 2, body, at);
    *der_len = at + 2;
    return 0;
}

static EVP_PKEY *pkey_from_pkcs8(const char *path)
{
    size_t length;
    uint8_t *der = read_file(path, &length);
    const unsigned char *cursor = der;
    PKCS8_PRIV_KEY_INFO *info = d2i_PKCS8_PRIV_KEY_INFO(NULL, &cursor, (long)length);
    EVP_PKEY *pkey;
    assert(info);
    assert(cursor == der + length);
    pkey = EVP_PKCS82PKEY(info);
    PKCS8_PRIV_KEY_INFO_free(info);
    assert(pkey);
    free(der);
    return pkey;
}

/* A synthetic SAP exchange: stock hashes the 64-byte pair with SHA-1, then
 * asks the platform to sign the 20-byte digest. */
static void sap_exchange(const uint8_t pair[64], unsigned char sha1[20])
{
    SHA_CTX ctx;
    assert(SHA1_Init_compat(&ctx) == 0);
    assert(SHA1_Update_compat(&ctx, NULL, 0) == 0);
    assert(SHA1_Update_compat(&ctx, pair, 40) == 0);
    assert(SHA1_Update_compat(&ctx, pair + 40, 24) == 0);
    assert(SHA1_Final_compat(sha1, &ctx) == 0);
}

static void check_ec_active(const char *key_path, const char *cert_path)
{
    EVP_PKEY *pkey = pkey_from_pkcs8(key_path);
    EC_KEY *ec = EVP_PKEY_get1_EC_KEY(pkey);
    uint8_t pair[64], pair2[64], sha256[32], sha256_2[32], sig[64], der[80];
    unsigned char sha1[20], sha1_2[20];
    size_t der_len, cert_len, i;
    uint8_t *cert_file, *out = NULL;
    size_t out_len = 0;
    int rc;
    assert(ec);
    for (i = 0; i < sizeof(pair); i++) {
        pair[i] = (uint8_t)(i * 3 + 1);
        pair2[i] = (uint8_t)(i * 5 + 7);
    }
    assert(SHA256(pair, sizeof(pair), sha256) != NULL);
    assert(SHA256(pair2, sizeof(pair2), sha256_2) != NULL);
    fake_sha1_calls = 0;
    fake_sign_calls = 0;
    /* Two back-to-back 64-byte SHA-1 hashes must both survive in the remap ring. */
    sap_exchange(pair, sha1);
    sap_exchange(pair2, sha1_2);
    /* The interposer forwarded every SHA-1 call to stock. */
    assert(fake_sha1_calls == 10);
    rc = APSMFiPlatform_CreateSignature(sha1, 20, &out, &out_len);
    assert(rc == 0 && out_len == 64);
    memcpy(sig, out, 64);
    free(out);
    assert(fake_sign_calls == 0);
    assert(raw_to_der(sig, der, &der_len) == 0);
    assert(ECDSA_verify(0, sha256, 32, der, (int)der_len, ec) == 1);
    out = NULL;
    out_len = 0;
    rc = APSMFiPlatform_CreateSignature(sha1_2, 20, &out, &out_len);
    assert(rc == 0 && out_len == 64);
    memcpy(sig, out, 64);
    free(out);
    assert(fake_sign_calls == 0);
    assert(raw_to_der(sig, der, &der_len) == 0);
    assert(ECDSA_verify(0, sha256_2, 32, der, (int)der_len, ec) == 1);
    /* MFi-Pair-Setup M4 bridge: 32-byte HKDF challenge hashed with private SHA-1
     * must remap to SHA-256(msg) through cp_mfi_file_record_sha1 / create_signature. */
    {
        uint8_t hkdf32[32], hkdf_sha256[32];
        unsigned char hkdf_sha1[20];
        for (i = 0; i < sizeof(hkdf32); i++)
            hkdf32[i] = (uint8_t)(0xa0 + i);
        assert(SHA1(hkdf32, sizeof(hkdf32), hkdf_sha1) != NULL);
        assert(SHA256(hkdf32, sizeof(hkdf32), hkdf_sha256) != NULL);
        cp_mfi_file_record_sha1(hkdf32, sizeof(hkdf32), hkdf_sha1);
        out = NULL;
        out_len = 0;
        rc = cp_mfi_file_create_signature(hkdf_sha1, 20, &out, &out_len);
        assert(rc == 0 && out_len == 64);
        memcpy(sig, out, 64);
        free(out);
        assert(fake_sign_calls == 0);
        assert(raw_to_der(sig, der, &der_len) == 0);
        assert(ECDSA_verify(0, hkdf_sha256, 32, der, (int)der_len, ec) == 1);
    }
    /* Direct 32-byte SHA-256 signing (MFi 3.0 path) also signs without remap. */
    out = NULL;
    out_len = 0;
    rc = APSMFiPlatform_CreateSignature(sha256, 32, &out, &out_len);
    assert(rc == 0 && out_len == 64);
    memcpy(sig, out, 64);
    free(out);
    assert(fake_sign_calls == 0);
    assert(raw_to_der(sig, der, &der_len) == 0);
    assert(ECDSA_verify(0, sha256, 32, der, (int)der_len, ec) == 1);
    /* Consumed remap or uncaptured digest falls through to stock. */
    memset(sha1, 0x33, sizeof(sha1));
    out = NULL;
    out_len = 0;
    rc = APSMFiPlatform_CreateSignature(sha1, 20, &out, &out_len);
    assert(rc == 7 && out_len == 4 && memcmp(out, "STK", 4) == 0);
    free(out);
    assert(fake_sign_calls == 1);
    /* The certificate is the file identity, byte for byte. */
    cert_file = read_file(cert_path, &cert_len);
    out = NULL;
    rc = APSMFiPlatform_CopyCertificate(&out, &out_len);
    assert(rc == 0 && out_len == cert_len && memcmp(out, cert_file, cert_len) == 0);
    free(out);
    out = NULL;
    out_len = 0;
    rc = cp_mfi_file_copy_certificate(&out, &out_len);
    assert(rc == 0 && out_len == cert_len && memcmp(out, cert_file, cert_len) == 0);
    free(out);
    free(cert_file);
    assert(fake_cert_calls == 0);
    EC_KEY_free(ec);
    EVP_PKEY_free(pkey);
}

static void check_rsa_active(const char *key_path, const char *cert_path)
{
    EVP_PKEY *pkey = pkey_from_pkcs8(key_path);
    RSA *rsa = EVP_PKEY_get1_RSA(pkey);
    uint8_t digest[20], *out = NULL;
    size_t out_len = 0, cert_len, i;
    uint8_t *cert_file;
    int rc;
    assert(rsa);
    for (i = 0; i < sizeof(digest); i++)
        digest[i] = (uint8_t)(i + 0x40);
    fake_sign_calls = 0;
    /* RSA needs no SHA-1 capture: the 20-byte digest signs directly (SAP + Pair-Setup M4). */
    rc = APSMFiPlatform_CreateSignature(digest, 20, &out, &out_len);
    assert(rc == 0 && out_len == 128);
    assert(RSA_verify(NID_sha1, digest, 20, out, (unsigned)out_len, rsa) == 1);
    free(out);
    out = NULL;
    out_len = 0;
    rc = cp_mfi_file_create_signature(digest, 20, &out, &out_len);
    assert(rc == 0 && out_len == 128);
    assert(RSA_verify(NID_sha1, digest, 20, out, (unsigned)out_len, rsa) == 1);
    free(out);
    assert(fake_sign_calls == 0);
    cert_file = read_file(cert_path, &cert_len);
    out = NULL;
    rc = APSMFiPlatform_CopyCertificate(&out, &out_len);
    assert(rc == 0 && out_len == cert_len && memcmp(out, cert_file, cert_len) == 0);
    free(out);
    out = NULL;
    out_len = 0;
    rc = cp_mfi_file_copy_certificate(&out, &out_len);
    assert(rc == 0 && out_len == cert_len && memcmp(out, cert_file, cert_len) == 0);
    free(out);
    free(cert_file);
    RSA_free(rsa);
    EVP_PKEY_free(pkey);
}

static void check_inactive(void)
{
    uint8_t digest[20], *out = NULL;
    size_t out_len = 0;
    SHA_CTX ctx;
    unsigned char md[20];
    memset(digest, 0x11, sizeof(digest));
    assert(SHA1_Init_compat(&ctx) == 0);
    assert(SHA1_Update_compat(&ctx, digest, sizeof(digest)) == 0);
    assert(SHA1_Final_compat(md, &ctx) == 0);
    assert(APSMFiPlatform_CreateSignature(digest, 20, &out, &out_len) == 7);
    assert(out_len == 4 && memcmp(out, "STK", 4) == 0);
    free(out);
    out = NULL;
    assert(APSMFiPlatform_CopyCertificate(&out, &out_len) == 7);
    assert(out_len == 6 && memcmp(out, "STKCER", 6) == 0);
    free(out);
    out = NULL;
    assert(cp_mfi_file_create_signature(digest, 20, &out, &out_len) == 7);
    assert(out_len == 4 && memcmp(out, "STK", 4) == 0);
    free(out);
    out = NULL;
    assert(cp_mfi_file_copy_certificate(&out, &out_len) == 7);
    assert(out_len == 6 && memcmp(out, "STKCER", 6) == 0);
    free(out);
    assert(fake_sign_calls == 2 && fake_cert_calls == 2);
}

int main(int argc, char **argv)
{
    const char *key_path, *cert_path;
    assert(argc == 2);
    if (!strcmp(argv[1], "inactive")) {
        assert(!getenv("CP_MFI_CERT_FILE") && !getenv("CP_MFI_KEY_FILE"));
        check_inactive();
    } else if (!strcmp(argv[1], "partial")) {
        assert(getenv("CP_MFI_CERT_FILE") && !getenv("CP_MFI_KEY_FILE"));
        check_inactive();
    } else {
        key_path = getenv("CP_MFI_KEY_FILE");
        cert_path = getenv("CP_MFI_CERT_FILE");
        assert(key_path && cert_path);
        if (!strcmp(argv[1], "ec-active"))
            check_ec_active(key_path, cert_path);
        else if (!strcmp(argv[1], "rsa-active"))
            check_rsa_active(key_path, cert_path);
        else
            return 2;
    }
    printf("file_mfi_hook_test %s passed\n", argv[1]);
    return 0;
}
