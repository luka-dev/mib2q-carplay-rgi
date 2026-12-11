/* Lab diagnostic + MFi 3.0 P-256 adapter, preloaded into stock dio_manager:
 * 1. Route stock libairplay CoreUtils log categories to /dev/shmem/airplay.log.
 * 2. Stock MU1316 libairplay (APSMFiSAP_Exchange) was built for MFi 2.0C (RSA,
 *    20-byte SHA-1 challenge). The lab MFi coprocessor serves the public MFi 3.0
 *    P-256 fixture, which iOS verifies over SHA-256(our_pub || peer_pub).
 *    Capture the 64-byte public-key pair hashed in SHA1_*_compat and, when
 *    APSMFiPlatform_CreateSignature is called with that 20-byte digest, sign
 *    its 32-byte SHA-256 through the real /dev/i2c8 MFi 3.0 coprocessor. */
#include <arpa/inet.h>
#include <devctl.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/asoundlib.h>
#include <sys/mman.h>
#include <sys/socket.h>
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

/* --- Lab MMIO control (0x0bb00000): labctl input + CarplayBus proxy + QSA audio tap --- */
#define LAB_GPU_CTRL_PA     0x0bb00000u
#define LAB_CTL_STATUS_REG  (0x100u / 4u)
#define LAB_CTL_DATA_REG    (0x104u / 4u)
#define LAB_CTL_MAGIC_REG   (0x108u / 4u)
#define LAB_CTL_MAGIC       0x4c43544cu /* "LCTL" */

#define LAB_AUD_PA_REG      (0x200u / 4u)
#define LAB_AUD_LEN_REG     (0x204u / 4u)
#define LAB_AUD_RATE_REG    (0x208u / 4u)
#define LAB_AUD_FMT_REG     (0x20cu / 4u)
#define LAB_AUD_CMD_REG     (0x210u / 4u)
#define LAB_AUD_MAGIC_REG   (0x214u / 4u)
#define LAB_AUD_BUF_BYTES   65536u

static volatile uint32_t *g_gpu_ctrl = NULL;
static uint8_t *g_aud_buf = NULL;
static uint64_t g_aud_pa = 0;
static pthread_mutex_t g_gpu_lock = PTHREAD_MUTEX_INITIALIZER;

static int lab_map_gpu_ctrl(void)
{
    pthread_mutex_lock(&g_gpu_lock);
    if (!g_gpu_ctrl) {
        volatile uint32_t *p = mmap_device_memory(
            NULL, 4096, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, LAB_GPU_CTRL_PA);
        if (p != MAP_FAILED) {
            g_gpu_ctrl = p;
        }
    }
    if (g_gpu_ctrl && !g_aud_buf) {
        uint8_t *b = mmap(NULL, LAB_AUD_BUF_BYTES, PROT_READ | PROT_WRITE,
                          MAP_PHYS | MAP_ANON, NOFD, 0);
        uint64_t pa = 0;
        if (b != MAP_FAILED && mem_offset(b, NOFD, LAB_AUD_BUF_BYTES, (off_t *)&pa, NULL) == 0) {
            g_aud_buf = b;
            g_aud_pa = pa;
        }
    }
    int ok = (g_gpu_ctrl != NULL);
    pthread_mutex_unlock(&g_gpu_lock);
    return ok;
}

/* --- Transparent CarplayBus (:19810) proxy so labctl can inject CMD_ALT_* frames --- */
static pthread_mutex_t g_bus_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_bus_inject_fd = -1;
static uint32_t g_bus_seq = 0x80000000u;

struct bus_relay_arg {
    int up_fd;
    int hook_fd;
};

static int write_all_fd(int fd, const uint8_t *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static void *bus_relay_thread(void *arg)
{
    struct bus_relay_arg *a = (struct bus_relay_arg *)arg;
    int up_fd = a->up_fd;
    int hook_fd = a->hook_fd;
    free(a);

    uint8_t buf[4096];
    for (;;) {
        struct pollfd pfds[2];
        pfds[0].fd = up_fd;   pfds[0].events = POLLIN; pfds[0].revents = 0;
        pfds[1].fd = hook_fd; pfds[1].events = POLLIN; pfds[1].revents = 0;
        int rc = poll(pfds, 2, 1000);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (rc == 0) continue;
        if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = recv(up_fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            pthread_mutex_lock(&g_bus_lock);
            int wrc = write_all_fd(hook_fd, buf, (size_t)n);
            pthread_mutex_unlock(&g_bus_lock);
            if (wrc != 0) break;
        }
        if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = recv(hook_fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            if (write_all_fd(up_fd, buf, (size_t)n) != 0) break;
        }
    }

    pthread_mutex_lock(&g_bus_lock);
    if (g_bus_inject_fd == hook_fd) {
        g_bus_inject_fd = -1;
    }
    pthread_mutex_unlock(&g_bus_lock);
    close(up_fd);
    close(hook_fd);
    return NULL;
}

int connect(int sockfd, const struct sockaddr *addr, socklen_t addrlen)
{
    typedef int (*connect_fn_t)(int, const struct sockaddr *, socklen_t);
    static connect_fn_t real_connect = NULL;
    if (!real_connect) real_connect = (connect_fn_t)dlsym(RTLD_NEXT, "connect");
    if (!real_connect) { errno = ENOSYS; return -1; }

    if (addr && addrlen >= sizeof(struct sockaddr_in) && addr->sa_family == AF_INET) {
        const struct sockaddr_in *sin = (const struct sockaddr_in *)addr;
        if (ntohs(sin->sin_port) == 19810 && ntohl(sin->sin_addr.s_addr) == INADDR_LOOPBACK) {
            int up_fd = socket(AF_INET, SOCK_STREAM, 0);
            if (up_fd >= 0) {
                int rc = real_connect(up_fd, addr, addrlen);
                if (rc == 0) {
                    int sp[2];
                    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0) {
                        int old_flags = fcntl(sockfd, F_GETFL, 0);
                        if (dup2(sp[0], sockfd) >= 0) {
                            close(sp[0]);
                            if (old_flags >= 0) {
                                fcntl(sockfd, F_SETFL, old_flags);
                            }
                            struct bus_relay_arg *arg = malloc(sizeof(*arg));
                            pthread_t tid;
                            if (arg) {
                                arg->up_fd = up_fd;
                                arg->hook_fd = sp[1];
                                pthread_mutex_lock(&g_bus_lock);
                                g_bus_inject_fd = sp[1];
                                pthread_mutex_unlock(&g_bus_lock);
                                if (pthread_create(&tid, NULL, bus_relay_thread, arg) == 0) {
                                    pthread_detach(tid);
                                    return 0;
                                }
                                free(arg);
                            }
                            pthread_mutex_lock(&g_bus_lock);
                            if (g_bus_inject_fd == sp[1]) g_bus_inject_fd = -1;
                            pthread_mutex_unlock(&g_bus_lock);
                            close(sp[1]);
                            close(up_fd);
                            errno = ECONNREFUSED;
                            return -1;
                        }
                        close(sp[0]);
                        close(sp[1]);
                    }
                    close(up_fd);
                } else {
                    int saved = errno;
                    close(up_fd);
                    errno = saved;
                    return -1;
                }
            }
        }
    }
    return real_connect(sockfd, addr, addrlen);
}

static void lab_bus_inject(uint16_t type, uint8_t flags, const uint8_t *payload, uint16_t len)
{
    uint8_t hdr[16];
    pthread_mutex_lock(&g_bus_lock);
    int fd = g_bus_inject_fd;
    if (fd >= 0) {
        uint32_t seq = ++g_bus_seq;
        hdr[0] = 0x43; hdr[1] = 0x50; hdr[2] = 0x48; hdr[3] = 0x42; /* "CPHB" */
        hdr[4] = (uint8_t)(seq >> 24); hdr[5] = (uint8_t)(seq >> 16);
        hdr[6] = (uint8_t)(seq >> 8);  hdr[7] = (uint8_t)seq;
        hdr[8] = (uint8_t)(type >> 8); hdr[9] = (uint8_t)type;
        hdr[10] = flags; hdr[11] = 0;
        hdr[12] = 0; hdr[13] = 0; hdr[14] = (uint8_t)(len >> 8); hdr[15] = (uint8_t)len;
        if (write_all_fd(fd, hdr, sizeof(hdr)) == 0 && len > 0) {
            (void)write_all_fd(fd, payload, len);
        }
    }
    pthread_mutex_unlock(&g_bus_lock);
}

/* --- Single-touch + Knob HID injection (direct into libairplay) --- */
static pthread_mutex_t g_touch_lock = PTHREAD_MUTEX_INITIALIZER;
static void *g_lab_touch_dev = NULL;
static void *g_lab_knob_dev = NULL;
static int (*g_hid_post_fn)(void *, const void *, size_t) = NULL;
static int g_lab_touch_registering = 0;

int _ScreenSetProperty(void *screen, uint32_t flags, void *property, void *qualifier, void *value)
{
    typedef int (*set_fn_t)(void *, uint32_t, void *, void *, void *);
    typedef void *ref;
    static set_fn_t real_set = NULL;
    if (!real_set) real_set = (set_fn_t)dlsym(RTLD_NEXT, "_ScreenSetProperty");
    if (!real_set) return -6705;

    if (property && value) {
        ref (*cf_str)(void *, const char *, uint32_t) = dlsym(RTLD_DEFAULT, "CFStringCreateWithCString");
        unsigned char (*cf_eq)(ref, ref) = dlsym(RTLD_DEFAULT, "CFEqual");
        unsigned char (*cf_num_get)(ref, int, void *) = dlsym(RTLD_DEFAULT, "CFNumberGetValue");
        ref (*cf_num_create)(void *, int, const void *) = dlsym(RTLD_DEFAULT, "CFNumberCreate");
        void (*cf_rel)(ref) = dlsym(RTLD_DEFAULT, "CFRelease");
        if (cf_str && cf_eq && cf_num_get && cf_num_create && cf_rel) {
            ref k_feat = cf_str(NULL, "features", 0x08000100u);
            if (k_feat) {
                if (cf_eq(property, k_feat)) {
                    int64_t feat = 0;
                    /* kCFNumberSInt64Type = 4 */
                    if (cf_num_get(value, 4, &feat)) {
                        int64_t next = feat | 0x08LL; /* HighFidelityTouch (bit 3) alongside Knob (bit 1) */
                        ref nv = cf_num_create(NULL, 4, &next);
                        if (nv) {
                            int rc = real_set(screen, flags, property, qualifier, nv);
                            cf_rel(nv);
                            cf_rel(k_feat);
                            fprintf(stderr, "[airplay_log] screen features 0x%llx -> 0x%llx rc=%d\n",
                                    (unsigned long long)feat, (unsigned long long)next, rc);
                            return rc;
                        }
                    }
                }
                cf_rel(k_feat);
            }
        }
    }
    return real_set(screen, flags, property, qualifier, value);
}

int HIDRegisterDevice(void *dev)
{
    typedef int (*reg_fn_t)(void *);
    typedef void *ref;
    typedef struct { uint16_t max_x, max_y; } touch_geom_t;
    static reg_fn_t real_reg = NULL;
    if (!real_reg) real_reg = (reg_fn_t)dlsym(RTLD_NEXT, "HIDRegisterDevice");
    if (!real_reg) return -6705;

    int rc = real_reg(dev);
    if (rc != 0 || !dev) return rc;

    ref (*cf_str)(void *, const char *, uint32_t) = dlsym(RTLD_DEFAULT, "CFStringCreateWithCString");
    unsigned char (*cf_str_get)(ref, char *, long, uint32_t) = dlsym(RTLD_DEFAULT, "CFStringGetCString");
    ref (*cf_data)(void *, const uint8_t *, long) = dlsym(RTLD_DEFAULT, "CFDataCreate");
    void (*cf_rel)(ref) = dlsym(RTLD_DEFAULT, "CFRelease");
    ref (*hid_copy)(void *, ref, ref, int *) = dlsym(RTLD_DEFAULT, "HIDDeviceCopyProperty");
    int (*hid_create)(void **, ref) = dlsym(RTLD_DEFAULT, "HIDDeviceCreateVirtual");
    int (*hid_set)(void *, ref, ref, ref) = dlsym(RTLD_DEFAULT, "HIDDeviceSetProperty");
    int (*hid_post)(void *, const void *, size_t) = dlsym(RTLD_DEFAULT, "HIDDevicePostReport");
    int (*hid_touch_desc)(uint8_t **, size_t *, const touch_geom_t *) =
        dlsym(RTLD_DEFAULT, "HIDSingleTouchScreenCreateDescriptor");

    /* Capture stock Knob device ("Eso_Knob" / "Knob") for direct rotary/button injection. */
    if (cf_str && cf_str_get && cf_rel && hid_copy && hid_post) {
        ref k_name = cf_str(NULL, "name", 0x08000100u);
        ref dname = k_name ? hid_copy(dev, k_name, NULL, NULL) : NULL;
        if (dname) {
            char nbuf[96];
            if (cf_str_get(dname, nbuf, sizeof(nbuf), 0x08000100u)) {
                fprintf(stderr, "[airplay_log] HIDRegisterDevice name=%s dev=%p\n", nbuf, dev);
                if (strstr(nbuf, "Knob") || strstr(nbuf, "knob")) {
                    pthread_mutex_lock(&g_touch_lock);
                    g_lab_knob_dev = dev;
                    g_hid_post_fn = hid_post;
                    pthread_mutex_unlock(&g_touch_lock);
                }
            }
            cf_rel(dname);
        }
        if (k_name) cf_rel(k_name);
    }

    pthread_mutex_lock(&g_touch_lock);
    if (g_lab_touch_dev || g_lab_touch_registering) {
        pthread_mutex_unlock(&g_touch_lock);
        return rc;
    }
    g_lab_touch_registering = 1;
    pthread_mutex_unlock(&g_touch_lock);

    /* Grab displayUUID from the first registered stock HID (knob/touchpad) and
     * register a companion 1024x480 single-touch digitizer HID for live clicks. */
    if (cf_str && cf_data && cf_rel && hid_copy && hid_create && hid_set && hid_post) {
        ref k_uuid = cf_str(NULL, "displayUUID", 0x08000100u);
        ref uuid = k_uuid ? hid_copy(dev, k_uuid, NULL, NULL) : NULL;
        if (uuid) {
            uint8_t *desc_bytes = NULL;
            size_t desc_len = 0;
            touch_geom_t geom = { 1023, 479 };
            int desc_ok = (hid_touch_desc && hid_touch_desc(&desc_bytes, &desc_len, &geom) == 0 && desc_bytes && desc_len > 0);
            void *tdev = NULL;
            if (desc_ok && hid_create(&tdev, NULL) == 0 && tdev) {
                ref k_desc = cf_str(NULL, "hidDescriptor", 0x08000100u);
                ref k_name = cf_str(NULL, "name", 0x08000100u);
                ref d_desc = cf_data(NULL, desc_bytes, (long)desc_len);
                ref d_name = cf_str(NULL, "Eso_TouchScreen", 0x08000100u);
                int ok = (k_desc && k_name && d_desc && d_name &&
                          hid_set(tdev, k_uuid, NULL, uuid) == 0 &&
                          hid_set(tdev, k_desc, NULL, d_desc) == 0 &&
                          hid_set(tdev, k_name, NULL, d_name) == 0 &&
                          real_reg(tdev) == 0);
                if (d_name) cf_rel(d_name);
                if (d_desc) cf_rel(d_desc);
                if (k_name) cf_rel(k_name);
                if (k_desc) cf_rel(k_desc);
                if (ok) {
                    pthread_mutex_lock(&g_touch_lock);
                    g_lab_touch_dev = tdev;
                    g_hid_post_fn = hid_post;
                    pthread_mutex_unlock(&g_touch_lock);
                    fprintf(stderr, "[airplay_log] registered virtual 1024x480 touch HID (desc=%zu)\n", desc_len);
                } else {
                    cf_rel(tdev);
                }
            }
            if (desc_bytes) free(desc_bytes);
            cf_rel(uuid);
        }
        if (k_uuid) cf_rel(k_uuid);
    }

    pthread_mutex_lock(&g_touch_lock);
    g_lab_touch_registering = 0;
    pthread_mutex_unlock(&g_touch_lock);
    return rc;
}

static void lab_touch_inject(uint8_t down, uint16_t x, uint16_t y)
{
    pthread_mutex_lock(&g_touch_lock);
    void *dev = g_lab_touch_dev;
    int (*post_fn)(void *, const void *, size_t) = g_hid_post_fn;
    pthread_mutex_unlock(&g_touch_lock);
    if (!dev || !post_fn) return;
    uint8_t report[5];
    report[0] = down ? 1 : 0;
    report[1] = (uint8_t)(x & 0xffu);
    report[2] = (uint8_t)(x >> 8);
    report[3] = (uint8_t)(y & 0xffu);
    report[4] = (uint8_t)(y >> 8);
    int rc = post_fn(dev, report, sizeof(report));
    fprintf(stderr, "[airplay_log] labctl touch down=%u (%u,%u) rc=%d\n", (unsigned)down, (unsigned)x, (unsigned)y, rc);
}

static void lab_knob_inject(uint8_t buttons, int8_t dx, int8_t dy, int8_t wheel)
{
    pthread_mutex_lock(&g_touch_lock);
    void *dev = g_lab_knob_dev;
    int (*post_fn)(void *, const void *, size_t) = g_hid_post_fn;
    pthread_mutex_unlock(&g_touch_lock);
    if (!dev || !post_fn) return;
    uint8_t report[4];
    report[0] = buttons;
    report[1] = (uint8_t)dx;
    report[2] = (uint8_t)dy;
    report[3] = (uint8_t)wheel;
    int rc = post_fn(dev, report, sizeof(report));
    fprintf(stderr, "[airplay_log] labctl knob btn=0x%02x dx=%d dy=%d wheel=%d rc=%d\n",
            (unsigned)buttons, (int)dx, (int)dy, (int)wheel, rc);
}

static int labctl_pop_byte(uint8_t *out)
{
    if (!g_gpu_ctrl) return 0;
    if ((g_gpu_ctrl[LAB_CTL_STATUS_REG] & 1u) == 0) return 0;
    *out = (uint8_t)(g_gpu_ctrl[LAB_CTL_DATA_REG] & 0xffu);
    return 1;
}

static void *labctl_thread(void *unused)
{
    (void)unused;
    if (!lab_map_gpu_ctrl()) return NULL;
    if (g_gpu_ctrl[LAB_CTL_MAGIC_REG] != LAB_CTL_MAGIC) return NULL;

    uint8_t pkt[520];
    for (;;) {
        uint8_t b = 0;
        if (!labctl_pop_byte(&b)) {
            usleep(10000);
            continue;
        }
        if (b != 0xa5u) continue;

        uint8_t hdr[3];
        int got = 0;
        for (int tries = 0; tries < 50 && got < 3; tries++) {
            if (labctl_pop_byte(&hdr[got])) got++;
            else usleep(1000);
        }
        if (got < 3) continue;

        uint8_t kind = hdr[0];
        uint16_t len = (uint16_t)(((uint16_t)hdr[1] << 8) | hdr[2]);
        if (len > 512) continue;

        got = 0;
        for (int tries = 0; tries < 200 && got < len; tries++) {
            if (labctl_pop_byte(&pkt[got])) got++;
            else usleep(1000);
        }
        if (got < len) continue;

        if (kind == 1 && len == 5) {
            uint16_t x = (uint16_t)(pkt[1] | ((uint16_t)pkt[2] << 8));
            uint16_t y = (uint16_t)(pkt[3] | ((uint16_t)pkt[4] << 8));
            if (x < 1024 && y < 480) {
                lab_touch_inject(pkt[0], x, y);
            }
        } else if (kind == 2 && len >= 3) {
            uint16_t type = (uint16_t)(((uint16_t)pkt[0] << 8) | pkt[1]);
            uint8_t flags = pkt[2];
            fprintf(stderr, "[airplay_log] labctl bus type=0x%04x len=%u\n", (unsigned)type, (unsigned)(len - 3));
            lab_bus_inject(type, flags, pkt + 3, (uint16_t)(len - 3));
        } else if (kind == 3 && len == 4) {
            lab_knob_inject(pkt[0], (int8_t)pkt[1], (int8_t)pkt[2], (int8_t)pkt[3]);
        }
    }
    return NULL;
}

/* --- Lab QSA audio sink: captures dio_manager PCM and streams via virt-gpu audio --- */
struct snd_pcm {
    int fd[2];
    int capture;
    snd_pcm_channel_params_t params;
};

static snd_pcm_t *g_qsa_devs[16];
static pthread_mutex_t g_qsa_lock = PTHREAD_MUTEX_INITIALIZER;

int snd_pcm_open_name(snd_pcm_t **out, char *name, int mode)
{
    snd_pcm_t *p = calloc(1, sizeof(*p));
    if (!p) return -ENOMEM;
    p->capture = (mode & SND_PCM_OPEN_CAPTURE) != 0;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, p->fd) != 0) {
        free(p);
        return -errno;
    }
    pthread_mutex_lock(&g_qsa_lock);
    unsigned i;
    for (i = 0; i < 16; ++i) {
        if (!g_qsa_devs[i]) { g_qsa_devs[i] = p; break; }
    }
    pthread_mutex_unlock(&g_qsa_lock);
    if (i == 16) {
        close(p->fd[0]); close(p->fd[1]); free(p);
        return -EMFILE;
    }
    if (p->capture) {
        (void)write(p->fd[1], "1", 1);
    }
    *out = p;
    (void)lab_map_gpu_ctrl();
    FILE *f = fopen("/dev/shmem/airplay.log", "a");
    if (f) {
        fprintf(f, "[airplay_log] QSA open %s mode=0x%x capture=%d\n",
                name ? name : "(null)", mode, p->capture);
        fclose(f);
    }
    return 0;
}

int snd_pcm_close(snd_pcm_t *p)
{
    if (!p) return 0;
    pthread_mutex_lock(&g_qsa_lock);
    for (unsigned i = 0; i < 16; ++i) {
        if (g_qsa_devs[i] == p) g_qsa_devs[i] = NULL;
    }
    pthread_mutex_unlock(&g_qsa_lock);
    close(p->fd[0]);
    close(p->fd[1]);
    free(p);
    return 0;
}

int devctl(int fd, int command, void *data, size_t length, int *info)
{
    int ours = 0;
    pthread_mutex_lock(&g_qsa_lock);
    for (unsigned i = 0; i < 16; ++i) {
        if (g_qsa_devs[i] && g_qsa_devs[i]->fd[0] == fd) {
            ours = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_qsa_lock);
    if (ours) {
        if ((unsigned)command == 0x8018fa01u && length == 24 && data) {
            if (info) *info = 0;
            return 0;
        }
        return ENOTSUP;
    }
    typedef int (*devctl_fn_t)(int, int, void *, size_t, int *);
    static devctl_fn_t real_devctl = NULL;
    if (!real_devctl) real_devctl = (devctl_fn_t)dlsym(RTLD_NEXT, "devctl");
    return real_devctl ? real_devctl(fd, command, data, length, info) : ENOSYS;
}

int snd_pcm_file_descriptor(snd_pcm_t *p, int channel)
{
    (void)channel;
    return p ? p->fd[0] : -1;
}

int snd_pcm_nonblock_mode(snd_pcm_t *p, int nonblock)
{
    if (!p) return -EINVAL;
    int flags = fcntl(p->fd[0], F_GETFL, 0);
    if (flags < 0) return -errno;
    if (fcntl(p->fd[0], F_SETFL, nonblock ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK)) < 0)
        return -errno;
    return 0;
}

unsigned snd_pcm_plugin_set_disable(snd_pcm_t *p, unsigned flags)
{
    (void)p; (void)flags;
    return 0;
}

int snd_pcm_plugin_info(snd_pcm_t *p, snd_pcm_channel_info_t *i)
{
    (void)p;
    if (!i) return -EINVAL;
    i->formats = SND_PCM_FMT_S16_LE | SND_PCM_FMT_S32_LE;
    i->rates = SND_PCM_RATE_48000 | SND_PCM_RATE_44100 | SND_PCM_RATE_16000;
    i->min_rate = 8000;
    i->max_rate = 48000;
    i->min_voices = 1;
    i->max_voices = 8;
    i->min_fragment_size = 256;
    i->max_fragment_size = 32768;
    i->max_buffer_size = 262144;
    return 0;
}

int snd_pcm_channel_info(snd_pcm_t *p, snd_pcm_channel_info_t *i)
{
    return snd_pcm_plugin_info(p, i);
}

int snd_pcm_plugin_params(snd_pcm_t *p, snd_pcm_channel_params_t *v)
{
    if (!p || !v) return -EINVAL;
    /* Mirror patched deva-ctrl-qc.so's fixed 16 ms hardware period (768 frames
     * at 48 kHz: 18432 B for 6ch S32_LE, 24576 B for 8ch S32_LE). */
    if (!p->capture && v->mode == SND_PCM_MODE_BLOCK &&
        v->format.format == SND_PCM_SFMT_S32_LE && v->format.rate == 48000 &&
        v->format.voices >= 6) {
        v->buf.block.frag_size = 768 * v->format.voices * 4;
    }
    p->params = *v;
    FILE *f = fopen("/dev/shmem/airplay.log", "a");
    if (f) {
        fprintf(f, "[airplay_log] QSA params voices=%d rate=%d fmt=%d frag=%d capture=%d\n",
                v->format.voices, v->format.rate, (int)v->format.format,
                v->buf.block.frag_size, p->capture);
        fclose(f);
    }
    return 0;
}

int snd_pcm_plugin_setup(snd_pcm_t *p, snd_pcm_channel_setup_t *v)
{
    if (!p || !v) return -EINVAL;
    v->format = p->params.format;
    v->mode = p->params.mode;
    v->buf.block.frag_size = p->params.buf.block.frag_size > 0 ? p->params.buf.block.frag_size : 2048;
    v->buf.block.frags = 8;
    v->buf.block.frags_min = 1;
    v->buf.block.frags_max = 8;
    v->msbits_per_sample = (p->params.format.format == SND_PCM_SFMT_S32_LE) ? 24 : 16;
    return 0;
}

int snd_pcm_plugin_prepare(snd_pcm_t *p, int channel) { (void)p; (void)channel; return 0; }
int snd_pcm_plugin_flush(snd_pcm_t *p, int channel) { (void)p; (void)channel; return 0; }
int snd_pcm_plugin_playback_drain(snd_pcm_t *p) { (void)p; return 0; }
int snd_pcm_playback_drain(snd_pcm_t *p) { (void)p; return 0; }
int snd_pcm_channel_prepare(snd_pcm_t *p, int channel) { (void)p; (void)channel; return 0; }
int snd_pcm_channel_flush(snd_pcm_t *p, int channel) { (void)p; (void)channel; return 0; }
int snd_pcm_plugin_drop(snd_pcm_t *p, int channel) { (void)p; (void)channel; return 0; }

int snd_pcm_plugin_status(snd_pcm_t *p, snd_pcm_channel_status_t *s)
{
    (void)p;
    if (!s) return -EINVAL;
    s->status = SND_PCM_STATUS_RUNNING;
    s->free = 262144;
    s->count = 0;
    return 0;
}

ssize_t snd_pcm_plugin_write(snd_pcm_t *p, const void *bytes, size_t length)
{
    if (!p || !bytes) return -EINVAL;
    unsigned rate = p->params.format.rate;
    unsigned channels = p->params.format.voices;
    unsigned bps = (p->params.format.format == SND_PCM_SFMT_S32_LE) ? 4u : 2u;
    if (!rate || !channels || length > LAB_AUD_BUF_BYTES || (length % (bps * channels)) != 0)
        return -EINVAL;

    if (!p->capture && lab_map_gpu_ctrl() && g_aud_buf) {
        pthread_mutex_lock(&g_gpu_lock);
        memcpy(g_aud_buf, bytes, length);
        g_gpu_ctrl[LAB_AUD_PA_REG]   = (uint32_t)g_aud_pa;
        g_gpu_ctrl[LAB_AUD_LEN_REG]  = (uint32_t)length;
        g_gpu_ctrl[LAB_AUD_RATE_REG] = rate;
        g_gpu_ctrl[LAB_AUD_FMT_REG]  = channels | ((bps * 8u) << 16);
        g_gpu_ctrl[LAB_AUD_CMD_REG]  = 1u;
        pthread_mutex_unlock(&g_gpu_lock);
    }
    usleep((useconds_t)((uint64_t)length * 1000000ULL / ((uint64_t)rate * channels * bps)));
    return (ssize_t)length;
}

ssize_t snd_pcm_plugin_read(snd_pcm_t *p, void *bytes, size_t length)
{
    if (!p || !bytes) return -EINVAL;
    unsigned rate = p->params.format.rate;
    unsigned channels = p->params.format.voices;
    unsigned bps = (p->params.format.format == SND_PCM_SFMT_S32_LE) ? 4u : 2u;
    if (!p->capture || !rate || !channels || length > LAB_AUD_BUF_BYTES || (length % (bps * channels)) != 0)
        return -EINVAL;
    memset(bytes, 0, length);
    usleep((useconds_t)((uint64_t)length * 1000000ULL / ((uint64_t)rate * channels * bps)));
    return (ssize_t)length;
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
    pthread_t thread, ctl_tid;
    if (pthread_create(&thread, 0, apply, 0) == 0)
        pthread_detach(thread);
    if (pthread_create(&ctl_tid, 0, labctl_thread, 0) == 0)
        pthread_detach(ctl_tid);
}
