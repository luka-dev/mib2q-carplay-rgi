/* File-backed MFi signing for head units without the USB-hub coprocessor.
 *
 * Shared by the QNX daemon (iAP2 AA02 challenges) and the wireless hook
 * (MFi-SAP). Factory libcrypto is resolved through dlopen at runtime and is
 * never a link dependency, mirroring probes/software_mfi_verify_qemu.c.
 *
 * All entry points are fail-closed (-1) on any parse, match or crypto error.
 * A process-wide mutex serializes every call: factory libcrypto predates the
 * 1.1 threading overhaul, and the hook runs on multithreaded dio_manager
 * HTTP workers. Sign operations are rare (once per authentication), so the
 * serialization cost is negligible.
 *
 * Supported identities: DER PKCS#8 RSA-1024 only (legacy 20-byte SHA-1 digest,
 * 128-byte PKCS#1 v1.5 signature; other RSA sizes are rejected) and DER PKCS#8 EC P-256 (32-byte SHA-256
 * digest, 64-byte raw r||s signature). Certificates may be DER X.509 or DER
 * PKCS#7 SignedData carrying the accessory certificate first.
 */
#include "qnx_filemfi.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define MHI2Q_FILEMFI_MAX_KEY 2048
#define MHI2Q_FILEMFI_MAX_CERT 1280
#define MHI2Q_FILEMFI_RSA_SIG 128
#define MHI2Q_FILEMFI_EC_RAW_SIG 64
#define MHI2Q_FILEMFI_EC_DER_SIG 80

/* Immutable OpenSSL ABI constants (identical across 0.9.8 / 1.0 / 1.1 / 3.x).
 * Using opaque handles and explicit function pointers avoids any build-time
 * dependency on OpenSSL headers or deprecation waivers across QNX/Linux/macOS. */
#define FILEMFI_NID_SHA1 64
#define FILEMFI_NID_SHA256 672
#define FILEMFI_NID_P256 415
#define FILEMFI_POINT_UNCOMPRESSED 4

typedef struct pkcs8_priv_key_info_st filemfi_pkcs8_t;
typedef struct evp_pkey_st filemfi_evp_pkey_t;
typedef struct rsa_st filemfi_rsa_t;
typedef struct ec_key_st filemfi_ec_key_t;
typedef struct ec_group_st filemfi_ec_group_t;
typedef struct ec_point_st filemfi_ec_point_t;
typedef struct x509_st filemfi_x509_t;
typedef struct bignum_ctx filemfi_bn_ctx_t;

static pthread_mutex_t filemfi_lock = PTHREAD_MUTEX_INITIALIZER;
static void *filemfi_lib;
static int filemfi_tried;

struct filemfi_api {
    filemfi_pkcs8_t *(*d2i_key)(filemfi_pkcs8_t **, const unsigned char **, long);
    void (*free_key_info)(filemfi_pkcs8_t *);
    filemfi_evp_pkey_t *(*pkey_from_key)(const filemfi_pkcs8_t *);
    void (*free_pkey)(filemfi_evp_pkey_t *);
    filemfi_rsa_t *(*get_rsa)(filemfi_evp_pkey_t *);
    filemfi_ec_key_t *(*get_ec)(filemfi_evp_pkey_t *);
    int (*rsa_sign)(int, const unsigned char *, unsigned int, unsigned char *,
                    unsigned int *, filemfi_rsa_t *);
    int (*rsa_size)(const filemfi_rsa_t *);
    void (*free_rsa)(filemfi_rsa_t *);
    int (*encode_rsa_public)(const filemfi_rsa_t *, unsigned char **);
    int (*ecdsa_sign)(int, const unsigned char *, int, unsigned char *,
                      unsigned int *, filemfi_ec_key_t *);
    void (*free_ec)(filemfi_ec_key_t *);
    const filemfi_ec_group_t *(*ec_group)(const filemfi_ec_key_t *);
    int (*curve_name)(const filemfi_ec_group_t *);
    const filemfi_ec_point_t *(*ec_point)(const filemfi_ec_key_t *);
    size_t (*point_octets)(const filemfi_ec_group_t *, const filemfi_ec_point_t *,
                           int, unsigned char *, size_t, filemfi_bn_ctx_t *);
    filemfi_x509_t *(*d2i_cert)(filemfi_x509_t **, const unsigned char **, long);
    filemfi_evp_pkey_t *(*cert_pubkey)(filemfi_x509_t *);
    void (*free_cert)(filemfi_x509_t *);
    unsigned char *(*sha256)(const unsigned char *, size_t, unsigned char *);
    void (*clear_error)(void);
};

static struct filemfi_api filemfi_fn;
static int filemfi_ready;

static void filemfi_wipe(void *ptr, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len--)
        *p++ = 0;
}

static void filemfi_clear_err(void)
{
    if (filemfi_fn.clear_error)
        filemfi_fn.clear_error();
}

static int filemfi_load_from(void *lib, struct filemfi_api *fn)
{
    memset(fn, 0, sizeof(*fn));
#define FILEMFI_LOAD(field, symbol) \
    fn->field = (__typeof__(fn->field))dlsym(lib, #symbol); \
    if (!fn->field) \
        return -1
    FILEMFI_LOAD(d2i_key, d2i_PKCS8_PRIV_KEY_INFO);
    FILEMFI_LOAD(free_key_info, PKCS8_PRIV_KEY_INFO_free);
    FILEMFI_LOAD(pkey_from_key, EVP_PKCS82PKEY);
    FILEMFI_LOAD(free_pkey, EVP_PKEY_free);
    FILEMFI_LOAD(get_rsa, EVP_PKEY_get1_RSA);
    FILEMFI_LOAD(get_ec, EVP_PKEY_get1_EC_KEY);
    FILEMFI_LOAD(rsa_sign, RSA_sign);
    FILEMFI_LOAD(rsa_size, RSA_size);
    FILEMFI_LOAD(free_rsa, RSA_free);
    FILEMFI_LOAD(encode_rsa_public, i2d_RSAPublicKey);
    FILEMFI_LOAD(ecdsa_sign, ECDSA_sign);
    FILEMFI_LOAD(free_ec, EC_KEY_free);
    FILEMFI_LOAD(ec_group, EC_KEY_get0_group);
    FILEMFI_LOAD(curve_name, EC_GROUP_get_curve_name);
    FILEMFI_LOAD(ec_point, EC_KEY_get0_public_key);
    FILEMFI_LOAD(point_octets, EC_POINT_point2oct);
    FILEMFI_LOAD(d2i_cert, d2i_X509);
    FILEMFI_LOAD(cert_pubkey, X509_get_pubkey);
    FILEMFI_LOAD(free_cert, X509_free);
    FILEMFI_LOAD(sha256, SHA256);
#undef FILEMFI_LOAD
    fn->clear_error = (void (*)(void))dlsym(lib, "ERR_clear_error");
    return 0;
}

static int filemfi_try_candidate(const char *path, struct filemfi_api *fn)
{
    void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!lib)
        return -1;
    if (filemfi_load_from(lib, fn) != 0) {
        dlclose(lib);
        return -1;
    }
    filemfi_lib = lib;
    return 0;
}

static int filemfi_api(void)
{
    static const char *candidates[] = {
        "/proc/boot/libcrypto.so.2",
        "/mnt/app/armle/usr/lib/libcrypto.so.2",
        "libcrypto.so.2",
        "libcrypto.so.3",
        "libcrypto.so.1.1",
        "libcrypto.so",
        "/opt/homebrew/opt/openssl@3/lib/libcrypto.dylib",
        "/usr/local/opt/openssl@3/lib/libcrypto.dylib",
        "libcrypto.dylib",
    };
    const char *override = getenv("MHI2Q_FILEMFI_LIBCRYPTO");
    struct filemfi_api fn;
    size_t i;
    if (filemfi_ready)
        return 0;
    if (filemfi_tried)
        return -1;
    filemfi_tried = 1;
    if (override && override[0] && filemfi_try_candidate(override, &fn) == 0) {
        filemfi_fn = fn;
        filemfi_ready = 1;
        return 0;
    }
    for (i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (filemfi_try_candidate(candidates[i], &fn) == 0) {
            filemfi_fn = fn;
            filemfi_ready = 1;
            return 0;
        }
    }
    return -1;
}

/* --- Strict DER helpers (bounds-checked, short/long lengths only) --- */

static int filemfi_length(const uint8_t **cursor, const uint8_t *end, size_t *length)
{
    size_t value, i, octets;
    if (*cursor >= end)
        return -1;
    value = **cursor;
    (*cursor)++;
    if (!(value & 0x80)) {
        *length = value;
        return 0;
    }
    octets = value & 0x7f;
    if (!octets || octets > 4 || (size_t)(end - *cursor) < octets)
        return -1;
    /* X.690 §10.1: long-form DER lengths must use the fewest octets. */
    if (**cursor == 0)
        return -1;
    value = 0;
    for (i = 0; i < octets; i++) {
        value = (value << 8) | **cursor;
        (*cursor)++;
    }
    if (value < 128)
        return -1;
    *length = value;
    return 0;
}

static int filemfi_tlv(const uint8_t **cursor, const uint8_t *end, uint8_t tag,
                       const uint8_t **body, size_t *length)
{
    size_t value;
    if (*cursor >= end || **cursor != tag)
        return -1;
    (*cursor)++;
    if (filemfi_length(cursor, end, &value) != 0)
        return -1;
    if ((size_t)(end - *cursor) < value)
        return -1;
    *body = *cursor;
    *length = value;
    *cursor += value;
    return 0;
}

/* First certificate of a PKCS#7 ContentInfo/SignedData blob. Only the DER
 * envelope is walked here; the extracted bytes are parsed by libcrypto. */
static int filemfi_pkcs7_first_cert(const uint8_t *der, size_t der_len,
                                    const uint8_t **cert, size_t *cert_len)
{
    static const uint8_t signed_data[] = {0x2a, 0x86, 0x48, 0x86,
                                          0xf7, 0x0d, 0x01, 0x07, 0x02};
    const uint8_t *cursor = der, *end = der + der_len;
    const uint8_t *body, *content, *set, *sequence;
    size_t length, content_len, set_len, sequence_len;
    if (filemfi_tlv(&cursor, end, 0x30, &body, &length) != 0 || cursor != end)
        return -1;
    cursor = body;
    end = body + length;
    if (filemfi_tlv(&cursor, end, 0x06, &body, &length) != 0)
        return -1;
    if (length != sizeof(signed_data) || memcmp(body, signed_data, length) != 0)
        return -1;
    if (filemfi_tlv(&cursor, end, 0xa0, &content, &content_len) != 0 || cursor != end)
        return -1;
    cursor = content;
    end = content + content_len;
    if (filemfi_tlv(&cursor, end, 0x30, &body, &length) != 0 || cursor != end)
        return -1;
    cursor = body;
    end = body + length;
    if (filemfi_tlv(&cursor, end, 0x02, &body, &length) != 0)
        return -1;
    if (filemfi_tlv(&cursor, end, 0x31, &body, &length) != 0)
        return -1;
    if (filemfi_tlv(&cursor, end, 0x30, &body, &length) != 0)
        return -1;
    /* Certificates [0] IMPLICIT SET: constructed 0xa0 of whole cert DERs. */
    if (filemfi_tlv(&cursor, end, 0xa0, &set, &set_len) != 0)
        return -1;
    cursor = set;
    end = set + set_len;
    sequence = cursor;
    if (filemfi_tlv(&cursor, end, 0x30, &body, &sequence_len) != 0)
        return -1;
    *cert = sequence;
    *cert_len = (size_t)(cursor - sequence);
    return 0;
}

/* Strict P-256 ECDSA DER to raw r||s, not a general ASN.1 parser. */
static int filemfi_der_to_raw(const uint8_t *der, size_t der_len, uint8_t raw[64])
{
    const uint8_t *cursor = der, *end = der + der_len;
    const uint8_t *body;
    size_t length, part;
    if (der_len < 8 || der_len > MHI2Q_FILEMFI_EC_DER_SIG)
        return -1;
    if (filemfi_tlv(&cursor, end, 0x30, &body, &length) != 0 || cursor != end)
        return -1;
    cursor = body;
    end = body + length;
    for (part = 0; part < 2; part++) {
        const uint8_t *value;
        size_t value_len;
        if (filemfi_tlv(&cursor, end, 0x02, &value, &value_len) != 0)
            return -1;
        if (!value_len || value_len > 33)
            return -1;
        if (value[0] == 0) {
            if (value_len < 2 || !(value[1] & 0x80))
                return -1;
            value++;
            value_len--;
        } else if (value[0] & 0x80) {
            return -1;
        }
        if (value_len > 32)
            return -1;
        {
            size_t i, zero = 1;
            for (i = 0; i < value_len; i++)
                zero = zero && value[i] == 0;
            if (zero)
                return -1;
        }
        memset(raw + part * 32, 0, 32 - value_len);
        memcpy(raw + part * 32 + 32 - value_len, value, value_len);
    }
    if (cursor != end)
        return -1;
    return 0;
}

static filemfi_evp_pkey_t *filemfi_from_key(const uint8_t *key, size_t key_len, int *type)
{
    const unsigned char *cursor = key;
    filemfi_pkcs8_t *info = NULL;
    filemfi_evp_pkey_t *pkey = NULL;
    *type = 0;
    if (!key || !key_len || key_len > MHI2Q_FILEMFI_MAX_KEY)
        return NULL;
    info = filemfi_fn.d2i_key(NULL, &cursor, (long)key_len);
    if (!info || cursor != key + key_len)
        goto cleanup;
    pkey = filemfi_fn.pkey_from_key(info);
    if (!pkey)
        goto cleanup;
    /* No EVP_PKEY_id: it is not exported by every libcrypto, so probe the
     * concrete key instead. */
    {
        filemfi_rsa_t *rsa = filemfi_fn.get_rsa(pkey);
        if (rsa) {
            /* RSA_sign writes RSA_size bytes into the caller's fixed
             * 128-byte buffer, so only RSA-1024 is accepted. */
            int bytes = filemfi_fn.rsa_size(rsa);
            filemfi_fn.free_rsa(rsa);
            if (bytes != MHI2Q_FILEMFI_RSA_SIG)
                goto cleanup;
            *type = MHI2Q_FILEMFI_RSA;
        } else {
            filemfi_ec_key_t *ec = filemfi_fn.get_ec(pkey);
            int p256 = 0;
            if (ec) {
                const filemfi_ec_group_t *group = filemfi_fn.ec_group(ec);
                p256 = group && filemfi_fn.curve_name(group) == FILEMFI_NID_P256;
                filemfi_fn.free_ec(ec);
            }
            if (!p256) {
                filemfi_fn.free_pkey(pkey);
                pkey = NULL;
                goto cleanup;
            }
            *type = MHI2Q_FILEMFI_EC_P256;
        }
    }
cleanup:
    if (info)
        filemfi_fn.free_key_info(info);
    if (!*type && pkey) {
        filemfi_fn.free_pkey(pkey);
        pkey = NULL;
    }
    return pkey;
}

static filemfi_x509_t *filemfi_from_cert(const uint8_t *cert, size_t cert_len)
{
    const unsigned char *cursor = cert;
    const uint8_t *inner;
    size_t inner_len;
    filemfi_x509_t *parsed;
    if (!cert || !cert_len || cert_len > MHI2Q_FILEMFI_MAX_CERT)
        return NULL;
    parsed = filemfi_fn.d2i_cert(NULL, &cursor, (long)cert_len);
    if (parsed) {
        if (cursor == cert + cert_len)
            return parsed;
        filemfi_fn.free_cert(parsed);
        return NULL;
    }
    if (filemfi_pkcs7_first_cert(cert, cert_len, &inner, &inner_len) != 0)
        return NULL;
    cursor = inner;
    parsed = filemfi_fn.d2i_cert(NULL, &cursor, (long)inner_len);
    if (!parsed || cursor != inner + inner_len) {
        if (parsed)
            filemfi_fn.free_cert(parsed);
        return NULL;
    }
    return parsed;
}

static int filemfi_rsa_match(filemfi_evp_pkey_t *a, filemfi_evp_pkey_t *b)
{
    filemfi_rsa_t *first = NULL, *second = NULL;
    /* Caller-provided i2d buffers avoid allocator pairing entirely; query the
     * exact encoded size with NULL first so i2d can never overrun the stack
     * even for a certificate with an oversized public exponent. */
    unsigned char der_first[512], der_second[512];
    unsigned char *at_first = der_first, *at_second = der_second;
    int first_len, second_len, match = -1;
    first = filemfi_fn.get_rsa(a);
    second = filemfi_fn.get_rsa(b);
    if (!first)
        goto done;
    if (!second) {
        match = 0;
        goto done;
    }
    if (filemfi_fn.rsa_size(first) != MHI2Q_FILEMFI_RSA_SIG)
        goto done;
    if (filemfi_fn.rsa_size(second) != MHI2Q_FILEMFI_RSA_SIG) {
        match = 0;
        goto done;
    }
    first_len = filemfi_fn.encode_rsa_public(first, NULL);
    second_len = filemfi_fn.encode_rsa_public(second, NULL);
    if (first_len <= 0 || second_len <= 0 ||
        first_len > (int)sizeof(der_first) ||
        second_len > (int)sizeof(der_second))
        goto done;
    if (first_len != second_len) {
        match = 0;
        goto done;
    }
    if (filemfi_fn.encode_rsa_public(first, &at_first) != first_len ||
        filemfi_fn.encode_rsa_public(second, &at_second) != second_len)
        goto done;
    match = memcmp(der_first, der_second, (size_t)first_len) == 0;
done:
    filemfi_wipe(der_first, sizeof(der_first));
    filemfi_wipe(der_second, sizeof(der_second));
    if (first)
        filemfi_fn.free_rsa(first);
    if (second)
        filemfi_fn.free_rsa(second);
    return match;
}

static int filemfi_ec_match(filemfi_evp_pkey_t *a, filemfi_evp_pkey_t *b)
{
    filemfi_ec_key_t *first = NULL, *second = NULL;
    const filemfi_ec_group_t *g1, *g2;
    const filemfi_ec_point_t *p1, *p2;
    uint8_t oct_first[65], oct_second[65];
    size_t first_len = 0, second_len = 0;
    int match = -1;
    first = filemfi_fn.get_ec(a);
    second = filemfi_fn.get_ec(b);
    if (!first)
        goto done;
    if (!second) {
        match = 0;
        goto done;
    }
    g1 = filemfi_fn.ec_group(first);
    g2 = filemfi_fn.ec_group(second);
    p1 = filemfi_fn.ec_point(first);
    p2 = filemfi_fn.ec_point(second);
    if (!g1 || !p1 || filemfi_fn.curve_name(g1) != FILEMFI_NID_P256)
        goto done;
    if (!g2 || !p2 || filemfi_fn.curve_name(g2) != FILEMFI_NID_P256) {
        match = 0;
        goto done;
    }
    first_len = filemfi_fn.point_octets(g1, p1, FILEMFI_POINT_UNCOMPRESSED,
                                        oct_first, sizeof(oct_first), NULL);
    second_len = filemfi_fn.point_octets(g2, p2, FILEMFI_POINT_UNCOMPRESSED,
                                         oct_second, sizeof(oct_second), NULL);
    if (first_len != sizeof(oct_first) || second_len != sizeof(oct_second))
        goto done;
    match = memcmp(oct_first, oct_second, first_len) == 0;
done:
    filemfi_wipe(oct_first, sizeof(oct_first));
    filemfi_wipe(oct_second, sizeof(oct_second));
    if (first)
        filemfi_fn.free_ec(first);
    if (second)
        filemfi_fn.free_ec(second);
    return match;
}

int mhi2q_filemfi_key_type(const uint8_t *key, unsigned key_len)
{
    filemfi_evp_pkey_t *pkey;
    int type = 0, result = -1;
    pthread_mutex_lock(&filemfi_lock);
    if (filemfi_api() != 0)
        goto done;
    pkey = filemfi_from_key(key, key_len, &type);
    if (pkey) {
        filemfi_fn.free_pkey(pkey);
        result = type;
    }
done:
    filemfi_clear_err();
    pthread_mutex_unlock(&filemfi_lock);
    return result;
}

int mhi2q_filemfi_match(const uint8_t *cert, unsigned cert_len,
                        const uint8_t *key, unsigned key_len)
{
    filemfi_evp_pkey_t *file_key = NULL, *cert_key = NULL;
    filemfi_x509_t *parsed = NULL;
    int key_type = 0, result = -1;
    pthread_mutex_lock(&filemfi_lock);
    if (filemfi_api() != 0)
        goto done;
    file_key = filemfi_from_key(key, key_len, &key_type);
    parsed = filemfi_from_cert(cert, cert_len);
    if (!file_key || !parsed)
        goto done;
    cert_key = filemfi_fn.cert_pubkey(parsed);
    if (!cert_key)
        goto done;
    if (key_type == MHI2Q_FILEMFI_RSA)
        result = filemfi_rsa_match(file_key, cert_key);
    else
        result = filemfi_ec_match(file_key, cert_key);
done:
    if (cert_key)
        filemfi_fn.free_pkey(cert_key);
    if (parsed)
        filemfi_fn.free_cert(parsed);
    if (file_key)
        filemfi_fn.free_pkey(file_key);
    filemfi_clear_err();
    pthread_mutex_unlock(&filemfi_lock);
    return result;
}

int mhi2q_filemfi_sign_rsa(const uint8_t *key, unsigned key_len,
                           const uint8_t digest[20], uint8_t sig[128],
                           unsigned *sig_len)
{
    filemfi_evp_pkey_t *pkey = NULL;
    filemfi_rsa_t *rsa = NULL;
    int key_type = 0, result = -1;
    unsigned length = 0;
    if (!digest || !sig || !sig_len)
        return -1;
    *sig_len = 0;
    pthread_mutex_lock(&filemfi_lock);
    if (filemfi_api() != 0)
        goto done;
    pkey = filemfi_from_key(key, key_len, &key_type);
    if (!pkey || key_type != MHI2Q_FILEMFI_RSA)
        goto done;
    rsa = filemfi_fn.get_rsa(pkey);
    if (!rsa)
        goto done;
    if (filemfi_fn.rsa_sign(FILEMFI_NID_SHA1, digest, 20, sig, &length, rsa) != 1)
        goto done;
    if (length != MHI2Q_FILEMFI_RSA_SIG)
        goto done;
    *sig_len = length;
    result = 0;
done:
    if (result != 0)
        filemfi_wipe(sig, MHI2Q_FILEMFI_RSA_SIG);
    if (rsa)
        filemfi_fn.free_rsa(rsa);
    if (pkey)
        filemfi_fn.free_pkey(pkey);
    filemfi_clear_err();
    pthread_mutex_unlock(&filemfi_lock);
    return result;
}

int mhi2q_filemfi_sign_ecdsa_raw(const uint8_t *key, unsigned key_len,
                                 const uint8_t digest[32], uint8_t sig[64])
{
    filemfi_evp_pkey_t *pkey = NULL;
    filemfi_ec_key_t *ec = NULL;
    uint8_t der[MHI2Q_FILEMFI_EC_DER_SIG];
    unsigned der_len = 0;
    int key_type = 0, result = -1;
    if (!digest || !sig)
        return -1;
    filemfi_wipe(sig, MHI2Q_FILEMFI_EC_RAW_SIG);
    pthread_mutex_lock(&filemfi_lock);
    if (filemfi_api() != 0)
        goto done;
    pkey = filemfi_from_key(key, key_len, &key_type);
    if (!pkey || key_type != MHI2Q_FILEMFI_EC_P256)
        goto done;
    ec = filemfi_fn.get_ec(pkey);
    if (!ec)
        goto done;
    /* ECDSA signs the supplied digest bytes as-is; the 32-byte input is
     * already the SHA-256 the phone expects. No second hash is applied. */
    if (filemfi_fn.ecdsa_sign(FILEMFI_NID_SHA256, digest, 32, der, &der_len, ec) != 1)
        goto done;
    if (der_len > sizeof(der) || filemfi_der_to_raw(der, der_len, sig) != 0) {
        filemfi_wipe(sig, MHI2Q_FILEMFI_EC_RAW_SIG);
        goto done;
    }
    result = 0;
done:
    filemfi_wipe(der, sizeof(der));
    if (ec)
        filemfi_fn.free_ec(ec);
    if (pkey)
        filemfi_fn.free_pkey(pkey);
    filemfi_clear_err();
    pthread_mutex_unlock(&filemfi_lock);
    return result;
}

int mhi2q_filemfi_sha256(const uint8_t *data, size_t len, uint8_t out[32])
{
    static const uint8_t empty = 0;
    const uint8_t *src;
    int result = -1;
    if (!out || (!data && len > 0))
        return -1;
    filemfi_wipe(out, 32);
    pthread_mutex_lock(&filemfi_lock);
    if (filemfi_api() != 0)
        goto done;
    src = len ? data : &empty;
    if (filemfi_fn.sha256(src, len, out) != out) {
        filemfi_wipe(out, 32);
        goto done;
    }
    result = 0;
done:
    filemfi_clear_err();
    pthread_mutex_unlock(&filemfi_lock);
    return result;
}
