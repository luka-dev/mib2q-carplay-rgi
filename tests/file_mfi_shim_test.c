/* Host execution test for wireless/daemon/src/qnx_filemfi.c, the file-backed
 * MFi signer shared by the QNX daemon and the wireless hook. The shim itself
 * resolves libcrypto through dlopen; this harness links libcrypto directly
 * only to verify signatures independently.
 *
 * Usage: file_mfi_shim_test FIXTURE_DIR RSA_KEY_DER RSA_CERT_DER EC_KEY2_DER
 *        RSA2048_KEY_DER
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/ecdsa.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>
#include <openssl/x509.h>

#include "qnx_filemfi.h"

static uint32_t rng_state = 0x12345678u;

static uint32_t rng_next(void)
{
    uint32_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_state = x;
    return x;
}

static uint8_t *read_file(const char *path, size_t *length, size_t cap)
{
    FILE *file = fopen(path, "rb");
    uint8_t *data;
    size_t got;
    long size;
    assert(file);
    assert(fseek(file, 0, SEEK_END) == 0);
    size = ftell(file);
    assert(size > 0 && (size_t)size <= cap);
    assert(fseek(file, 0, SEEK_SET) == 0);
    data = malloc((size_t)size);
    assert(data);
    got = fread(data, 1, (size_t)size, file);
    assert(got == (size_t)size);
    fclose(file);
    *length = (size_t)size;
    return data;
}

/* Strict raw r||s to DER for independent verification. */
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
    assert(at <= 70);
    der[0] = 0x30;
    der[1] = (uint8_t)at;
    memcpy(der + 2, body, at);
    *der_len = at + 2;
    return 0;
}

static EVP_PKEY *pkey_from_pkcs8(const uint8_t *der, size_t len)
{
    const unsigned char *cursor = der;
    PKCS8_PRIV_KEY_INFO *info = d2i_PKCS8_PRIV_KEY_INFO(NULL, &cursor, (long)len);
    EVP_PKEY *pkey = NULL;
    assert(info);
    assert(cursor == der + len);
    pkey = EVP_PKCS82PKEY(info);
    PKCS8_PRIV_KEY_INFO_free(info);
    assert(pkey);
    return pkey;
}

static int raw_is_zero(const uint8_t sig[64])
{
    size_t i;
    for (i = 0; i < 64; i++)
        if (sig[i])
            return 0;
    return 1;
}

static void check_ec_sign(const uint8_t *key, size_t key_len)
{
    EVP_PKEY *pkey = pkey_from_pkcs8(key, key_len);
    EC_KEY *ec = EVP_PKEY_get1_EC_KEY(pkey);
    uint8_t digest[32], sig[64], der[80];
    size_t der_len, i, trial;
    assert(ec);
    memset(digest, 0, sizeof(digest));
    assert(mhi2q_filemfi_sign_ecdsa_raw(key, (unsigned)key_len, digest, sig) == 0);
    assert(!raw_is_zero(sig));
    assert(raw_to_der(sig, der, &der_len) == 0);
    assert(ECDSA_verify(0, digest, 32, der, (int)der_len, ec) == 1);
    memset(digest, 0xff, sizeof(digest));
    assert(mhi2q_filemfi_sign_ecdsa_raw(key, (unsigned)key_len, digest, sig) == 0);
    assert(raw_to_der(sig, der, &der_len) == 0);
    assert(ECDSA_verify(0, digest, 32, der, (int)der_len, ec) == 1);
    for (trial = 0; trial < 200; trial++) {
        for (i = 0; i < sizeof(digest); i++)
            digest[i] = (uint8_t)rng_next();
        assert(mhi2q_filemfi_sign_ecdsa_raw(key, (unsigned)key_len, digest, sig) == 0);
        assert(raw_to_der(sig, der, &der_len) == 0);
        assert(ECDSA_verify(0, digest, 32, der, (int)der_len, ec) == 1);
        /* A corrupted signature must fail the same verifier. */
        der[der_len - 1] ^= 0x01;
        assert(ECDSA_verify(0, digest, 32, der, (int)der_len, ec) != 1);
    }
    EC_KEY_free(ec);
    EVP_PKEY_free(pkey);
}

static void check_rsa_sign(const uint8_t *key, size_t key_len)
{
    EVP_PKEY *pkey = pkey_from_pkcs8(key, key_len);
    RSA *rsa = EVP_PKEY_get1_RSA(pkey);
    uint8_t digest[20], sig[128];
    unsigned sig_len = 0;
    size_t i, trial;
    assert(rsa);
    memset(digest, 0x5a, sizeof(digest));
    assert(mhi2q_filemfi_sign_rsa(key, (unsigned)key_len, digest, sig, &sig_len) == 0);
    assert(sig_len == 128);
    assert(RSA_verify(NID_sha1, digest, 20, sig, sig_len, rsa) == 1);
    sig[64] ^= 0x01;
    assert(RSA_verify(NID_sha1, digest, 20, sig, sig_len, rsa) != 1);
    for (trial = 0; trial < 50; trial++) {
        for (i = 0; i < sizeof(digest); i++)
            digest[i] = (uint8_t)rng_next();
        sig_len = 0;
        assert(mhi2q_filemfi_sign_rsa(key, (unsigned)key_len, digest, sig, &sig_len) == 0);
        assert(sig_len == 128);
        assert(RSA_verify(NID_sha1, digest, 20, sig, sig_len, rsa) == 1);
    }
    RSA_free(rsa);
    EVP_PKEY_free(pkey);
}

static void check_sha256(void)
{
    static const size_t lengths[] = {0, 1, 3, 55, 56, 63, 64, 65, 128};
    uint8_t buf[128], got[32], want[32];
    size_t i, k;
    for (i = 0; i < sizeof(buf); i++)
        buf[i] = (uint8_t)(i * 37u + 11u);
    assert(mhi2q_filemfi_sha256(buf, 64, NULL) != 0);
    assert(mhi2q_filemfi_sha256(NULL, 1, got) != 0);
    assert(mhi2q_filemfi_sha256(NULL, 0, got) == 0);
    assert(SHA256((const unsigned char *)"", 0, want) == want);
    assert(memcmp(got, want, 32) == 0);
    for (k = 0; k < sizeof(lengths) / sizeof(lengths[0]); k++) {
        size_t len = lengths[k];
        assert(mhi2q_filemfi_sha256(buf, len, got) == 0);
        assert(SHA256(buf, len, want) == want);
        assert(memcmp(got, want, 32) == 0);
    }
}

static void check_reject(const uint8_t *cert, size_t cert_len,
                         const uint8_t *key, size_t key_len)
{
    uint8_t *mutated;
    size_t i, trial;
    /* Every truncation of either input must fail closed, never crash. */
    for (i = 0; i < cert_len; i++)
        assert(mhi2q_filemfi_match(cert, (unsigned)i, key, (unsigned)key_len) != 1);
    for (i = 0; i < key_len; i++)
        assert(mhi2q_filemfi_match(cert, (unsigned)cert_len, key, (unsigned)i) != 1);
    mutated = malloc(cert_len > key_len ? cert_len : key_len);
    assert(mutated);
    for (trial = 0; trial < 20000; trial++) {
        size_t at, span;
        int which = (int)(rng_next() & 1);
        const uint8_t *src = which ? key : cert;
        size_t src_len = which ? key_len : cert_len;
        int rc;
        memcpy(mutated, src, src_len);
        at = rng_next() % src_len;
        span = 1 + rng_next() % 8;
        if (at + span > src_len)
            span = src_len - at;
        for (i = 0; i < span; i++)
            mutated[at + i] ^= (uint8_t)(1 + rng_next() % 255);
        if (which)
            rc = mhi2q_filemfi_match(cert, (unsigned)cert_len, mutated, (unsigned)src_len);
        else
            rc = mhi2q_filemfi_match(mutated, (unsigned)src_len, key, (unsigned)key_len);
        assert(rc == -1 || rc == 0 || rc == 1);
    }
    free(mutated);
}

int main(int argc, char **argv)
{
    char cert_path[1024], key_path[1024];
    uint8_t *cert, *key, *rsa_key, *rsa_cert, *ec_key2, *rsa_big, *ec384_cert;
    uint8_t digest32[32], sig64[64], digest20[20], sig128[128];
    uint8_t guarded[128 + 256];
    unsigned sig_len = 0;
    size_t cert_len, key_len, rsa_key_len, rsa_cert_len, ec_key2_len, rsa_big_len, ec384_cert_len, i;
    assert(argc == 7);
    assert(snprintf(cert_path, sizeof(cert_path), "%s/certificate.p7b", argv[1]) > 0);
    assert(snprintf(key_path, sizeof(key_path), "%s/identity.pk8", argv[1]) > 0);
    cert = read_file(cert_path, &cert_len, 1280);
    key = read_file(key_path, &key_len, 2048);
    rsa_key = read_file(argv[2], &rsa_key_len, 2048);
    rsa_cert = read_file(argv[3], &rsa_cert_len, 1280);
    ec_key2 = read_file(argv[4], &ec_key2_len, 2048);
    rsa_big = read_file(argv[5], &rsa_big_len, 2048);
    ec384_cert = read_file(argv[6], &ec384_cert_len, 1280);
    assert(cert_len == 607 && key_len == 67);

    assert(mhi2q_filemfi_key_type(key, (unsigned)key_len) == 2);
    assert(mhi2q_filemfi_key_type(rsa_key, (unsigned)rsa_key_len) == 1);
    assert(mhi2q_filemfi_key_type(cert, (unsigned)cert_len) == -1);
    assert(mhi2q_filemfi_key_type(NULL, 0) == -1);
    assert(mhi2q_filemfi_key_type(key, 0) == -1);

    assert(mhi2q_filemfi_match(cert, (unsigned)cert_len, key, (unsigned)key_len) == 1);
    assert(mhi2q_filemfi_match(rsa_cert, (unsigned)rsa_cert_len,
                               rsa_key, (unsigned)rsa_key_len) == 1);
    assert(mhi2q_filemfi_match(cert, (unsigned)cert_len, ec_key2, (unsigned)ec_key2_len) == 0);
    assert(mhi2q_filemfi_match(rsa_cert, (unsigned)rsa_cert_len,
                               key, (unsigned)key_len) == 0);
    assert(mhi2q_filemfi_match(cert, (unsigned)cert_len, rsa_key, (unsigned)rsa_key_len) == 0);
    assert(mhi2q_filemfi_match(ec384_cert, (unsigned)ec384_cert_len,
                               key, (unsigned)key_len) == 0);
    assert(mhi2q_filemfi_match(ec384_cert, (unsigned)ec384_cert_len,
                               rsa_key, (unsigned)rsa_key_len) == 0);
    assert(mhi2q_filemfi_match(NULL, 0, key, (unsigned)key_len) == -1);
    assert(mhi2q_filemfi_match(cert, (unsigned)cert_len, NULL, 0) == -1);
    /* Shim must leave the calling thread's OpenSSL error queue clean. */
    assert(ERR_peek_error() == 0);

    check_sha256();
    check_ec_sign(key, key_len);
    check_rsa_sign(rsa_key, rsa_key_len);
    /* Clear errors pushed by the harness's own negative verify checks above so
     * the final assertion checks the shim's error-queue hygiene cleanly. */
    ERR_clear_error();
    /* Wrong key type for each signer fails closed. */
    memset(digest32, 1, sizeof(digest32));
    assert(mhi2q_filemfi_sign_ecdsa_raw(rsa_key, (unsigned)rsa_key_len,
                                        digest32, sig64) != 0);
    memset(digest20, 1, sizeof(digest20));
    assert(mhi2q_filemfi_sign_rsa(key, (unsigned)key_len, digest20, sig128, &sig_len) != 0);
    assert(mhi2q_filemfi_sign_rsa(rsa_key, (unsigned)rsa_key_len, NULL, sig128, &sig_len) != 0);
    assert(mhi2q_filemfi_sign_ecdsa_raw(key, (unsigned)key_len, NULL, sig64) != 0);

    /* RSA-2048 would make RSA_sign write 256 bytes into the 128-byte
     * buffer: it must be rejected before signing, with nothing written past
     * the signature area. */
    assert(mhi2q_filemfi_key_type(rsa_big, (unsigned)rsa_big_len) == -1);
    memset(guarded, 0xa5, sizeof(guarded));
    assert(mhi2q_filemfi_sign_rsa(rsa_big, (unsigned)rsa_big_len, digest20,
                                  guarded, &sig_len) != 0);
    assert(sig_len == 0);
    for (i = 128; i < sizeof(guarded); i++)
        assert(guarded[i] == 0xa5);

    check_reject(cert, cert_len, key, key_len);
    check_reject(rsa_cert, rsa_cert_len, rsa_key, rsa_key_len);

    free(cert);
    free(key);
    free(rsa_key);
    free(rsa_cert);
    free(ec_key2);
    free(rsa_big);
    free(ec384_cert);
    assert(ERR_peek_error() == 0);
    printf("file_mfi_shim_test passed\n");
    return 0;
}
