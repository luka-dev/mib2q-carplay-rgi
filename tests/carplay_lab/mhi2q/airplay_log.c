/* Lab diagnostic + MFi 3.0 P-256 adapter, preloaded into stock dio_manager:
 * 1. Route stock libairplay CoreUtils log categories to /dev/shmem/airplay.log.
 * 2. Stock MU1316 libairplay (APSMFiSAP_Exchange) was built for MFi 2.0C (RSA,
 *    20-byte SHA-1 challenge). The lab MFi coprocessor serves the public MFi 3.0
 *    P-256 fixture, which iOS verifies over SHA-256(our_pub || peer_pub).
 *    Capture the 64-byte public-key pair hashed in SHA1_*_compat and, when
 *    APSMFiPlatform_CreateSignature is called with that 20-byte digest, sign
 *    its 32-byte SHA-256 through the real /dev/i2c8 MFi 3.0 coprocessor. */
#include <devctl.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

extern void LogControl(const char *control);

/* --- Self-contained SHA-256 (FIPS 180-4) --- */
static const uint32_t sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t rotr32(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32u - n));
}

static void sha256_block(uint32_t st[8], const uint8_t blk[64])
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)blk[i * 4] << 24) | ((uint32_t)blk[i * 4 + 1] << 16) |
               ((uint32_t)blk[i * 4 + 2] << 8) | (uint32_t)blk[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
    uint32_t e = st[4], f = st[5], g = st[6], h = st[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + sha256_k[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
    st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

static void sha256_64(const uint8_t in[64], uint8_t out[32])
{
    uint32_t st[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    uint8_t pad[64];
    sha256_block(st, in);
    memset(pad, 0, sizeof(pad));
    pad[0] = 0x80;
    /* 64 bytes = 512 bits = 0x200 */
    pad[62] = 0x02;
    pad[63] = 0x00;
    sha256_block(st, pad);
    for (int i = 0; i < 8; i++) {
        out[i * 4]     = (uint8_t)(st[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(st[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(st[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(st[i]);
    }
}

/* --- Track 64-byte SHA1 inputs from APSMFiSAP_Exchange --- */
#define SHA1_TRACK_SLOTS 8
struct sha1_track {
    void *ctx;
    uint8_t buf[64];
    size_t len;
    int overflow;
};

static pthread_mutex_t mfi_lock = PTHREAD_MUTEX_INITIALIZER;
static struct sha1_track sha1_slots[SHA1_TRACK_SLOTS];
static uint8_t last_sap_sha1[20];
static uint8_t last_sap_sha256[32];
static int last_sap_valid = 0;

int SHA1_Init_compat(void *ctx)
{
    typedef int (*fn_t)(void *);
    static fn_t real_fn = NULL;
    if (!real_fn) real_fn = (fn_t)dlsym(RTLD_NEXT, "SHA1_Init_compat");
    pthread_mutex_lock(&mfi_lock);
    int slot = -1;
    for (int i = 0; i < SHA1_TRACK_SLOTS; i++) {
        if (sha1_slots[i].ctx == ctx || sha1_slots[i].ctx == NULL) {
            slot = i;
            break;
        }
    }
    if (slot < 0) slot = 0;
    sha1_slots[slot].ctx = ctx;
    sha1_slots[slot].len = 0;
    sha1_slots[slot].overflow = 0;
    pthread_mutex_unlock(&mfi_lock);
    return real_fn ? real_fn(ctx) : 0;
}

int SHA1_Update_compat(void *ctx, const void *data, size_t len)
{
    typedef int (*fn_t)(void *, const void *, size_t);
    static fn_t real_fn = NULL;
    if (!real_fn) real_fn = (fn_t)dlsym(RTLD_NEXT, "SHA1_Update_compat");
    pthread_mutex_lock(&mfi_lock);
    for (int i = 0; i < SHA1_TRACK_SLOTS; i++) {
        if (sha1_slots[i].ctx == ctx) {
            if (!sha1_slots[i].overflow && sha1_slots[i].len + len <= 64) {
                memcpy(sha1_slots[i].buf + sha1_slots[i].len, data, len);
                sha1_slots[i].len += len;
            } else {
                sha1_slots[i].overflow = 1;
            }
            break;
        }
    }
    pthread_mutex_unlock(&mfi_lock);
    return real_fn ? real_fn(ctx, data, len) : 0;
}

int SHA1_Final_compat(unsigned char *md, void *ctx)
{
    typedef int (*fn_t)(unsigned char *, void *);
    static fn_t real_fn = NULL;
    if (!real_fn) real_fn = (fn_t)dlsym(RTLD_NEXT, "SHA1_Final_compat");
    int rc = real_fn ? real_fn(md, ctx) : 0;
    pthread_mutex_lock(&mfi_lock);
    for (int i = 0; i < SHA1_TRACK_SLOTS; i++) {
        if (sha1_slots[i].ctx == ctx) {
            if (!sha1_slots[i].overflow && sha1_slots[i].len == 64 && md) {
                memcpy(last_sap_sha1, md, 20);
                sha256_64(sha1_slots[i].buf, last_sap_sha256);
                last_sap_valid = 1;
            }
            sha1_slots[i].ctx = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&mfi_lock);
    return rc;
}

/* --- /dev/i2c8 MFi 3.0 P-256 signing helper (matches MU1316 libairplay ABI) --- */
#define LAB_DCMD_I2C_SEND     0x80100505u
#define LAB_DCMD_I2C_SENDRECV 0xC0140507u
#define LAB_DCMD_I2C_LOCK     0x00000508u
#define LAB_DCMD_I2C_UNLOCK   0x00000509u
#define LAB_MFI_ADDR          0x11u
#define LAB_I2C_FMT_7BIT      2u

struct lab_i2c_send {
    uint32_t addr, fmt, len, stop;
};

struct lab_i2c_sendrecv {
    uint32_t addr, fmt, send_len, recv_len, stop;
};

static int mfi_i2c_write(int fd, uint8_t reg, const uint8_t *data, size_t len)
{
    struct lab_i2c_send hdr = { LAB_MFI_ADDR, LAB_I2C_FMT_7BIT, (uint32_t)(1 + len), 1 };
    iov_t siov[3], riov[1];
    SETIOV(&siov[0], &hdr, sizeof(hdr));
    SETIOV(&siov[1], &reg, 1);
    SETIOV(&siov[2], (void *)data, len);
    SETIOV(&riov[0], &hdr, sizeof(hdr));
    for (int tries = 0; tries < 50; tries++) {
        int info = 0;
        int rc = devctlv(fd, LAB_DCMD_I2C_SEND, 3, 1, siov, riov, &info);
        if (rc == 0 && (size_t)info == 1 + len)
            return 0;
        usleep(5000);
    }
    return -1;
}

static int mfi_i2c_read(int fd, uint8_t reg, uint8_t *out, size_t len)
{
    struct lab_i2c_sendrecv hdr = { LAB_MFI_ADDR, LAB_I2C_FMT_7BIT, 1, (uint32_t)len, 1 };
    iov_t siov[2], riov[2];
    SETIOV(&siov[0], &hdr, sizeof(hdr));
    SETIOV(&siov[1], &reg, 1);
    SETIOV(&riov[0], &hdr, sizeof(hdr));
    SETIOV(&riov[1], out, len);
    for (int tries = 0; tries < 50; tries++) {
        int info = 0;
        int rc = devctlv(fd, LAB_DCMD_I2C_SENDRECV, 2, 2, siov, riov, &info);
        if (rc == 0 && (size_t)info == len)
            return 0;
        usleep(5000);
    }
    return -1;
}

static int mfi30_sign_sha256(const uint8_t digest[32], uint8_t **outSigPtr, size_t *outSigLen)
{
    int fd = open("/dev/i2c8", O_RDWR);
    if (fd < 0)
        return -1;
    devctl(fd, LAB_DCMD_I2C_LOCK, NULL, 0, NULL);

    int rc = -1;
    uint8_t chal_len[2] = { 0x00, 0x20 };
    uint8_t cmd = 0x01;
    uint8_t status = 0;
    uint8_t sig_len_be[2] = { 0, 0 };
    uint8_t *sig = NULL;
    size_t sig_len = 0;

    if (mfi_i2c_write(fd, 0x20, chal_len, 2) != 0) goto out;
    if (mfi_i2c_write(fd, 0x21, digest, 32) != 0) goto out;
    if (mfi_i2c_write(fd, 0x10, &cmd, 1) != 0) goto out;

    for (int poll = 0; poll < 50; poll++) {
        usleep(20000);
        if (mfi_i2c_read(fd, 0x10, &status, 1) != 0) goto out;
        if (status == 0x10) break;
        if (status & 0x80) goto out;
    }
    if (status != 0x10) goto out;

    if (mfi_i2c_read(fd, 0x11, sig_len_be, 2) != 0) goto out;
    sig_len = ((size_t)sig_len_be[0] << 8) | sig_len_be[1];
    if (sig_len == 0 || sig_len > 256) goto out;

    sig = (uint8_t *)malloc(sig_len);
    if (!sig) goto out;
    if (mfi_i2c_read(fd, 0x12, sig, sig_len) != 0) {
        free(sig);
        goto out;
    }

    *outSigPtr = sig;
    *outSigLen = sig_len;
    rc = 0;

out:
    devctl(fd, LAB_DCMD_I2C_UNLOCK, NULL, 0, NULL);
    close(fd);
    return rc;
}

int APSMFiPlatform_CreateSignature(const void *inDigestPtr, size_t inDigestLen,
                                   uint8_t **outSigPtr, size_t *outSigLen)
{
    typedef int (*fn_t)(const void *, size_t, uint8_t **, size_t *);
    static fn_t real_fn = NULL;
    if (!real_fn) real_fn = (fn_t)dlsym(RTLD_NEXT, "APSMFiPlatform_CreateSignature");

    uint8_t digest32[32];
    int matched = 0;
    if (inDigestPtr && inDigestLen == 20) {
        pthread_mutex_lock(&mfi_lock);
        if (last_sap_valid && memcmp(inDigestPtr, last_sap_sha1, 20) == 0) {
            memcpy(digest32, last_sap_sha256, 32);
            matched = 1;
        }
        pthread_mutex_unlock(&mfi_lock);
    }

    if (matched) {
        int rc = mfi30_sign_sha256(digest32, outSigPtr, outSigLen);
        FILE *f = fopen("/dev/shmem/airplay.log", "a");
        if (f) {
            fprintf(f, "[airplay_log] MFi 3.0 P-256 /dev/i2c8 sign rc=%d sig_len=%zu\n",
                    rc, rc == 0 ? *outSigLen : 0);
            fclose(f);
        }
        if (rc == 0)
            return 0;
    }
    return real_fn ? real_fn(inDigestPtr, inDigestLen, outSigPtr, outSigLen) : -1;
}

static void *apply(void *unused)
{
    (void)unused;
    for (int i = 0; i < 90; i++) {
        LogControl(".*:output=file;path=/dev/shmem/airplay.log,level=verbose");
        LogControl("?.*:output=file;path=/dev/shmem/airplay.log,level=verbose");
        sleep(1);
    }
    return 0;
}

__attribute__((constructor)) static void airplay_log(void)
{
    pthread_t thread;
    if (pthread_create(&thread, 0, apply, 0) == 0)
        pthread_detach(thread);
}
