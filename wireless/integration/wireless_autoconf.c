/* Autonomous per-unit Wireless CarPlay environment generator for MHI2Q.
 *
 * Reads live AP settings from /mnt/persist/var/fw/persistence.sqlite (read-only)
 * and /tmp/uaputl.cfg, verifies PBKDF2-HMAC-SHA1(passphrase, SSID) == PSK,
 * discovers Device ID via the same getifaddrs() walk as stock libairplay.so
 * (GetPrimaryMACAddress), reads Bluetooth MAC from persistence partition
 * 0x01B800E1, selects a free custom-IE slot via uaputl (respecting the
 * fail-closed /tmp/mhi2q_wifi_control.pending marker), preserves explicit
 * user pins in any existing wireless_carplay.env, and writes mode-0600 output
 * atomically with single-quote shell escaping. Never logs credentials.
 */
#define _POSIX_C_SOURCE 200809L
#ifdef __QNXNTO__
#define _QNX_SOURCE 1
#else
#define _DEFAULT_SOURCE 1
#endif

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#ifdef __QNXNTO__
#include <net/if_dl.h>
#elif defined(__linux__)
#include <netpacket/packet.h>
#endif
#include <poll.h>
#include <signal.h>
#include <sqlite3.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define AP_PARTITION 0x01B800E1LL
#define KEY_PASSPHRASE 39
#define KEY_WLAN_INFO  40
#define KEY_BT_INFO    60
#define KEY_IP_ADDRESS 62

/* ---- Minimal self-contained SHA-1 + HMAC-SHA1 + PBKDF2-HMAC-SHA1 ---------- */

typedef struct {
    uint32_t h[5];
    uint64_t len;
    uint8_t buf[64];
    size_t used;
} sha1_ctx;

static uint32_t rol32(uint32_t v, unsigned n) { return (v << n) | (v >> (32 - n)); }

static void sha1_block(sha1_ctx *c, const uint8_t b[64])
{
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) {
        w[i] = ((uint32_t)b[i * 4] << 24) | ((uint32_t)b[i * 4 + 1] << 16) |
               ((uint32_t)b[i * 4 + 2] << 8) | (uint32_t)b[i * 4 + 3];
    }
    for (int i = 16; i < 80; ++i)
        w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

    uint32_t a = c->h[0], bb = c->h[1], cc = c->h[2], d = c->h[3], e = c->h[4];
    for (int i = 0; i < 80; ++i) {
        uint32_t f, k;
        if (i < 20)      { f = (bb & cc) | ((~bb) & d); k = 0x5A827999U; }
        else if (i < 40) { f = bb ^ cc ^ d;             k = 0x6ED9EBA1U; }
        else if (i < 60) { f = (bb & cc) | (bb & d) | (cc & d); k = 0x8F1BBCDCU; }
        else             { f = bb ^ cc ^ d;             k = 0xCA62C1D6U; }
        uint32_t t = rol32(a, 5) + f + e + k + w[i];
        e = d; d = cc; cc = rol32(bb, 30); bb = a; a = t;
    }
    c->h[0] += a; c->h[1] += bb; c->h[2] += cc; c->h[3] += d; c->h[4] += e;
}

static void sha1_init(sha1_ctx *c)
{
    c->h[0] = 0x67452301U; c->h[1] = 0xEFCDAB89U; c->h[2] = 0x98BADCFEU;
    c->h[3] = 0x10325476U; c->h[4] = 0xC3D2E1F0U;
    c->len = 0; c->used = 0;
}

static void sha1_update(sha1_ctx *c, const void *data, size_t n)
{
    const uint8_t *p = (const uint8_t *)data;
    c->len += (uint64_t)n * 8U;
    while (n > 0) {
        size_t take = 64 - c->used;
        if (take > n) take = n;
        memcpy(c->buf + c->used, p, take);
        c->used += take; p += take; n -= take;
        if (c->used == 64) { sha1_block(c, c->buf); c->used = 0; }
    }
}

static void sha1_final(sha1_ctx *c, uint8_t out[20])
{
    uint64_t bits = c->len;
    uint8_t pad = 0x80;
    sha1_update(c, &pad, 1);
    pad = 0;
    while (c->used != 56) sha1_update(c, &pad, 1);
    uint8_t lenbe[8];
    for (int i = 0; i < 8; ++i) lenbe[7 - i] = (uint8_t)(bits >> (i * 8));
    sha1_update(c, lenbe, 8);
    for (int i = 0; i < 5; ++i) {
        out[i * 4]     = (uint8_t)(c->h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(c->h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(c->h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(c->h[i]);
    }
}

static void hmac_sha1(const uint8_t *key, size_t klen,
                      const uint8_t *msg, size_t mlen, uint8_t out[20])
{
    uint8_t kbuf[64];
    memset(kbuf, 0, sizeof(kbuf));
    if (klen > 64) {
        sha1_ctx c; sha1_init(&c); sha1_update(&c, key, klen); sha1_final(&c, kbuf);
    } else {
        memcpy(kbuf, key, klen);
    }
    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; ++i) { ipad[i] = kbuf[i] ^ 0x36; opad[i] = kbuf[i] ^ 0x5c; }
    uint8_t inner[20];
    sha1_ctx c;
    sha1_init(&c); sha1_update(&c, ipad, 64); sha1_update(&c, msg, mlen); sha1_final(&c, inner);
    sha1_init(&c); sha1_update(&c, opad, 64); sha1_update(&c, inner, 20); sha1_final(&c, out);
}

static void pbkdf2_hmac_sha1_32(const char *pass, const char *salt, uint8_t dk[32])
{
    size_t plen = strlen(pass), slen = strlen(salt);
    uint8_t msg[64 + 4];
    if (slen > 64) return;
    memcpy(msg, salt, slen);
    for (uint32_t blk = 1; blk <= 2; ++blk) {
        msg[slen]     = (uint8_t)(blk >> 24);
        msg[slen + 1] = (uint8_t)(blk >> 16);
        msg[slen + 2] = (uint8_t)(blk >> 8);
        msg[slen + 3] = (uint8_t)(blk);
        uint8_t u[20], t[20];
        hmac_sha1((const uint8_t *)pass, plen, msg, slen + 4, u);
        memcpy(t, u, 20);
        for (int iter = 1; iter < 4096; ++iter) {
            hmac_sha1((const uint8_t *)pass, plen, u, 20, u);
            for (int j = 0; j < 20; ++j) t[j] ^= u[j];
        }
        size_t off = (blk - 1) * 20;
        size_t copy = (blk == 1) ? 20 : 12;
        memcpy(dk + off, t, copy);
    }
}

/* ---- Helpers -------------------------------------------------------------- */

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int parse_and_format_mac(const char *in, char out[18])
{
    uint8_t b[6];
    if (!in || strlen(in) != 17) return -1;
    for (int i = 0; i < 6; ++i) {
        int hi = hex_val(in[i * 3]), lo = hex_val(in[i * 3 + 1]);
        if (hi < 0 || lo < 0) return -1;
        if (i < 5 && in[i * 3 + 2] != ':') return -1;
        b[i] = (uint8_t)((hi << 4) | lo);
    }
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
             b[0], b[1], b[2], b[3], b[4], b[5]);
    return 0;
}

static int valid_ipv4(const char *s)
{
    struct in_addr a;
    if (!s || inet_pton(AF_INET, s, &a) != 1) return 0;
    uint32_t h = ntohl(a.s_addr);
    if (h == 0 || (h >> 24) == 127 || (h >> 28) == 0xE) return 0;
    return 1;
}

static int has_control_chars(const char *s, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == 0x7f) return 1;
    }
    return 0;
}

static int decode_hex_bytes(const char *hex, uint8_t *out, size_t nbytes)
{
    if (!hex || strlen(hex) != nbytes * 2) return -1;
    for (size_t i = 0; i < nbytes; ++i) {
        int hi = hex_val(hex[i * 2]), lo = hex_val(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 0;
}

static int consttime_eq(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < n; ++i) diff |= (uint8_t)(a[i] ^ b[i]);
    return diff == 0;
}

/* ---- Existing env reader -------------------------------------------------- */

typedef struct {
    int manual;
    char bt_mac[18];
    char device_id[18];
    char ie_index[8];
    char model[64];
    char serial[64];
    char hardware[64];
    char pairing_id[256];
    char ie_monitor[16];
    char vehicle_engine[32];
} existing_pins;

static int unquote_shell_value(const char *src, char *dst, size_t cap)
{
    while (*src == ' ' || *src == '\t') ++src;
    size_t len = strlen(src);
    while (len > 0 && (src[len - 1] == '\n' || src[len - 1] == '\r' ||
                       src[len - 1] == ' '  || src[len - 1] == '\t')) --len;
    size_t o = 0;
    if (len >= 2 && src[0] == '\'' && src[len - 1] == '\'') {
        size_t i = 1;
        while (i < len - 1) {
            if (src[i] == '\'' && i + 3 < len - 1 &&
                src[i + 1] == '\\' && src[i + 2] == '\'' && src[i + 3] == '\'') {
                if (o + 1 >= cap) return -1;
                dst[o++] = '\'';
                i += 4;
            } else {
                if (o + 1 >= cap) return -1;
                dst[o++] = src[i++];
            }
        }
    } else if (len >= 2 && src[0] == '"' && src[len - 1] == '"') {
        for (size_t i = 1; i < len - 1; ++i) {
            if (src[i] == '\\' && i + 1 < len - 1) ++i;
            if (o + 1 >= cap) return -1;
            dst[o++] = src[i];
        }
    } else {
        for (size_t i = 0; i < len; ++i) {
            if (src[i] == '#') break;
            if (o + 1 >= cap) return -1;
            dst[o++] = src[i];
        }
        while (o > 0 && (dst[o - 1] == ' ' || dst[o - 1] == '\t')) --o;
    }
    dst[o] = '\0';
    return 0;
}

static void copy_bounded(char *dst, size_t cap, const char *src)
{
    size_t n = strlen(src);
    if (n < cap) memcpy(dst, src, n + 1);
}

static void read_existing_env(const char *path, existing_pins *pins)
{
    memset(pins, 0, sizeof(*pins));
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        const char *p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '#' || *p == '\0' || *p == '\n') continue;
        if (strncmp(p, "export ", 7) == 0) {
            p += 7;
            while (*p == ' ' || *p == '\t') ++p;
        }
        const char *eq = strchr(p, '=');
        if (!eq) continue;
        size_t klen = (size_t)(eq - p);
        char val[512];
        if (unquote_shell_value(eq + 1, val, sizeof(val)) != 0 || val[0] == '\0')
            continue;
        if (klen == 15 && memcmp(p, "MHI2Q_CP_MANUAL", 15) == 0 && strcmp(val, "1") == 0)
            pins->manual = 1;
        else if (klen == 15 && memcmp(p, "MHI2Q_CP_BT_MAC", 15) == 0)
            (void)parse_and_format_mac(val, pins->bt_mac);
        else if (klen == 18 && memcmp(p, "MHI2Q_CP_DEVICE_ID", 18) == 0)
            (void)parse_and_format_mac(val, pins->device_id);
        else if (klen == 17 && memcmp(p, "MHI2Q_CP_IE_INDEX", 17) == 0 &&
                 strlen(val) == 1 && val[0] >= '0' && val[0] <= '3')
            copy_bounded(pins->ie_index, sizeof(pins->ie_index), val);
        else if (klen == 14 && memcmp(p, "MHI2Q_CP_MODEL", 14) == 0)
            copy_bounded(pins->model, sizeof(pins->model), val);
        else if (klen == 15 && memcmp(p, "MHI2Q_CP_SERIAL", 15) == 0)
            copy_bounded(pins->serial, sizeof(pins->serial), val);
        else if (klen == 17 && memcmp(p, "MHI2Q_CP_HARDWARE", 17) == 0)
            copy_bounded(pins->hardware, sizeof(pins->hardware), val);
        else if (klen == 19 && memcmp(p, "MHI2Q_CP_PAIRING_ID", 19) == 0)
            copy_bounded(pins->pairing_id, sizeof(pins->pairing_id), val);
        else if (klen == 27 && memcmp(p, "MHI2Q_CP_IE_MONITOR_SECONDS", 27) == 0)
            copy_bounded(pins->ie_monitor, sizeof(pins->ie_monitor), val);
        else if (klen == 19 && memcmp(p, "IAP2_VEHICLE_ENGINE", 19) == 0)
            copy_bounded(pins->vehicle_engine, sizeof(pins->vehicle_engine), val);
    }
    fclose(f);
}

/* ---- SQLite persistence reader -------------------------------------------- */

static int read_type2_string(sqlite3 *db, int key, char *out, size_t cap)
{
    static const char *sql =
        "SELECT d.type, d.value FROM \"persistence-data\" d "
        "JOIN \"persistence-partitions\" p ON p.id = d.partition "
        "WHERE p.name = ? AND d.key = ?";
    sqlite3_stmt *st = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);
    if (rc != SQLITE_OK) return -1;
    sqlite3_bind_int64(st, 1, AP_PARTITION);
    sqlite3_bind_int(st, 2, key);
    int ok = -1;
    if (sqlite3_step(st) == SQLITE_ROW) {
        int typ = sqlite3_column_int(st, 0);
        const uint8_t *blob = (const uint8_t *)sqlite3_column_blob(st, 1);
        int blen = sqlite3_column_bytes(st, 1);
        if (typ == 2 && blob && blen >= 3 && blob[0] == 0) {
            size_t slen = ((size_t)blob[1] << 8) | (size_t)blob[2];
            if (slen == (size_t)blen - 3 && slen < cap &&
                !memchr(blob + 3, '\0', slen) &&
                !has_control_chars((const char *)(blob + 3), slen)) {
                memcpy(out, blob + 3, slen);
                out[slen] = '\0';
                ok = 0;
            }
        }
    }
    sqlite3_finalize(st);
    return ok;
}

static uint32_t read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

/* Scan a type-5 tagged persistence record (be32 tag, be32 len, bytes[len])
 * for the first valid XX:XX:XX:XX:XX:XX MAC string (tag == 8, len == 17). */
static int read_type5_first_mac(sqlite3 *db, int key, char out[18])
{
    static const char *sql =
        "SELECT d.type, d.value FROM \"persistence-data\" d "
        "JOIN \"persistence-partitions\" p ON p.id = d.partition "
        "WHERE p.name = ? AND d.key = ?";
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_int64(st, 1, AP_PARTITION);
    sqlite3_bind_int(st, 2, key);
    int ok = -1;
    if (sqlite3_step(st) == SQLITE_ROW) {
        int typ = sqlite3_column_int(st, 0);
        const uint8_t *b = (const uint8_t *)sqlite3_column_blob(st, 1);
        size_t n = (size_t)sqlite3_column_bytes(st, 1);
        if (typ == 5 && b && n >= 8) {
            size_t off = 0;
            while (off + 8 <= n) {
                uint32_t tag = read_be32(b + off);
                if (tag == 0) break;
                uint32_t len = read_be32(b + off + 4);
                off += 8;
                if (len > n - off) break;
                if (tag == 8 && len == 17) {
                    char tmp[18];
                    memcpy(tmp, b + off, 17);
                    tmp[17] = '\0';
                    if (parse_and_format_mac(tmp, out) == 0) {
                        ok = 0;
                        break;
                    }
                }
                off += len;
            }
        }
    }
    sqlite3_finalize(st);
    return ok;
}

/* ---- /tmp/uaputl.cfg parser ----------------------------------------------- */

static int parse_uaputl_cfg(const char *path,
                            char ssid[33], char psk_hex[65], int *channel)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int got_ssid = 0, got_psk = 0, got_ch = 0;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        const char *p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '#' || *p == '\0' || *p == '\n') continue;
        const char *eq = strchr(p, '=');
        if (!eq) continue;
        const char *ke = eq;
        while (ke > p && (ke[-1] == ' ' || ke[-1] == '\t')) --ke;
        size_t klen = (size_t)(ke - p);
        char val[256];
        if (unquote_shell_value(eq + 1, val, sizeof(val)) != 0 || val[0] == '\0')
            continue;
        if (klen == 4 && memcmp(p, "SSID", 4) == 0) {
            size_t l = strlen(val);
            if (l < 1 || l > 32 || has_control_chars(val, l)) { fclose(f); return -1; }
            memcpy(ssid, val, l + 1);
            ++got_ssid;
        } else if (klen == 3 && memcmp(p, "PSK", 3) == 0) {
            if (strlen(val) != 64) { fclose(f); return -1; }
            memcpy(psk_hex, val, 65);
            ++got_psk;
        } else if (klen == 7 && memcmp(p, "Channel", 7) == 0) {
            char *end = NULL;
            long ch = strtol(val, &end, 10);
            if (!end || *end != '\0' || ch < 1 || ch > 11) { fclose(f); return -1; }
            *channel = (int)ch;
            ++got_ch;
        }
    }
    fclose(f);
    return (got_ssid == 1 && got_psk == 1 && got_ch == 1) ? 0 : -1;
}

/* ---- Primary MAC (matches stock libairplay.so GetPrimaryMACAddress) ------- */

static int discover_primary_mac(char out[18])
{
    const char *override = getenv("MHI2Q_AUTOCONF_DEVICE_ID");
    if (override && *override) return parse_and_format_mac(override, out);

    struct ifaddrs *list = NULL;
    if (getifaddrs(&list) != 0 || !list) return -1;
    int found = -1;
    for (struct ifaddrs *ia = list; ia; ia = ia->ifa_next) {
        if (!(ia->ifa_flags & IFF_UP) || !ia->ifa_addr) continue;
#ifdef __QNXNTO__
        if (ia->ifa_addr->sa_family != AF_LINK) continue;
        const struct sockaddr_dl *sdl = (const struct sockaddr_dl *)ia->ifa_addr;
        if (sdl->sdl_alen != 6) continue;
        const uint8_t *m = (const uint8_t *)LLADDR(sdl);
#elif defined(__linux__)
        if (ia->ifa_flags & IFF_LOOPBACK) continue;
        if (ia->ifa_addr->sa_family != AF_PACKET) continue;
        const struct sockaddr_ll *sll = (const struct sockaddr_ll *)ia->ifa_addr;
        if (sll->sll_halen != 6) continue;
        const uint8_t *m = (const uint8_t *)sll->sll_addr;
#else
        continue;
#endif
        snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
                 m[0], m[1], m[2], m[3], m[4], m[5]);
        found = 0;
        break;
    }
    freeifaddrs(list);
    return found;
}

/* ---- uaputl custom IE slot discovery (bounded 3s timeout) ----------------- */

static uint64_t mono_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static int run_uaputl_query(const char *uaputl_path, const char *pending_path,
                            char *out, size_t cap)
{
    struct stat st;
    if (stat(pending_path, &st) == 0) {
        fprintf(stderr, "wireless_autoconf: pending radio marker at %s; refusing uaputl\n",
                pending_path);
        return -1;
    }
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return -1; }
    if (pid == 0) {
        close(pfd[0]);
        (void)dup2(pfd[1], STDOUT_FILENO);
        (void)dup2(pfd[1], STDERR_FILENO);
        close(pfd[1]);
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) { (void)dup2(dn, STDIN_FILENO); if (dn > 2) close(dn); }
        execl(uaputl_path, uaputl_path, "-i", "uap0", "sys_cfg_custom_ie", (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0) (void)fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);

    size_t used = 0;
    int eof = 0;
    uint64_t deadline = mono_ms() + 3000ULL;
    while (!eof) {
        uint64_t now = mono_ms();
        if (now >= deadline) break;
        struct pollfd pf = { .fd = pfd[0], .events = POLLIN };
        int pr = poll(&pf, 1, (int)(deadline - now));
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) break;
        char buf[512];
        ssize_t n = read(pfd[0], buf, sizeof(buf));
        if (n > 0) {
            size_t take = (used + (size_t)n < cap - 1) ? (size_t)n : (cap - 1 - used);
            if (take > 0) { memcpy(out + used, buf, take); used += take; }
        } else if (n == 0) {
            eof = 1;
        } else if (errno != EAGAIN && errno != EINTR) {
            break;
        }
    }
    close(pfd[0]);
    out[used] = '\0';

    int status = 0;
    pid_t got = 0;
    while (mono_ms() < deadline) {
        got = waitpid(pid, &status, WNOHANG);
        if (got == pid) break;
        struct timespec ts = { 0, 20000000L };
        nanosleep(&ts, NULL);
    }
    if (got != pid) {
        (void)kill(pid, SIGKILL);
        (void)waitpid(pid, &status, 0);
        return -1;
    }
    if (!eof || !WIFEXITED(status) || WEXITSTATUS(status) != 0) return -1;
    return 0;
}

static int select_ie_slot(const char *uaputl_path, const char *pending_path, int *slot_out)
{
    char text[16384];
    if (run_uaputl_query(uaputl_path, pending_path, text, sizeof(text)) != 0)
        return -1;
    if (!strstr(text, "Querying custom IE successful")) return -1;

    /* State per slot 0..3: 0 = empty/absent, 1 = occupied by other, 2 = ours (Apple Device IE) */
    int state[4] = { 0, 0, 0, 0 };
    char *cursor = text;
    int cur = -1;
    int expecting_bytes = 0;
    uint8_t head[6];
    int head_len = 0;

    while (*cursor) {
        char *nl = strchr(cursor, '\n');
        if (nl) *nl = '\0';
        char *s = cursor;
        while (*s == ' ' || *s == '\t') ++s;
        size_t slen = strlen(s);
        while (slen > 0 && (s[slen - 1] == '\r' || s[slen - 1] == ' ' || s[slen - 1] == '\t'))
            s[--slen] = '\0';

        if (strncmp(s, "Index [", 7) == 0 && s[7] >= '0' && s[7] <= '3' && s[8] == ']') {
            cur = s[7] - '0';
            expecting_bytes = 0;
            head_len = 0;
        } else if (cur >= 0 && strncmp(s, "IE Buffer: len=", 15) == 0) {
            int len = atoi(s + 15);
            if (len > 0) {
                state[cur] = 1;
                expecting_bytes = 1;
                head_len = 0;
            } else {
                state[cur] = 0;
                expecting_bytes = 0;
            }
        } else if (cur >= 0 && expecting_bytes && head_len < 6) {
            const char *p = s;
            while (*p && head_len < 6) {
                while (*p == ' ' || *p == '\t') ++p;
                if (!p[0] || !p[1]) break;
                int hi = hex_val(p[0]), lo = hex_val(p[1]);
                if (hi < 0 || lo < 0) break;
                head[head_len++] = (uint8_t)((hi << 4) | lo);
                p += 2;
            }
            if (head_len == 6 &&
                head[0] == 0xdd && head[1] == 0x18 &&
                head[2] == 0x00 && head[3] == 0xa0 &&
                head[4] == 0x40 && head[5] == 0x00) {
                state[cur] = 2;
            }
        }
        if (!nl) break;
        cursor = nl + 1;
    }

    static const int order[4] = { 2, 3, 1, 0 };
    for (int i = 0; i < 4; ++i) {
        if (state[order[i]] == 2) { *slot_out = order[i]; return 0; }
    }
    for (int i = 0; i < 4; ++i) {
        if (state[order[i]] == 0) { *slot_out = order[i]; return 0; }
    }
    return -1;
}

/* ---- Atomic mode-0600 shell-safe writer ----------------------------------- */

static int format_env_text(char *buf, size_t cap,
                           const char *bt_mac, const char *device_id,
                           int ie_index, const char *model,
                           const char *serial, const char *hardware,
                           const char *ssid, const char *passphrase,
                           int channel, const char *ip_addr,
                           const existing_pins *pins)
{
    char ch_buf[16], ie_buf[16];
    snprintf(ch_buf, sizeof(ch_buf), "%d", channel);
    snprintf(ie_buf, sizeof(ie_buf), "%d", ie_index);

    size_t off = 0;
    int n = snprintf(buf + off, cap - off,
                     "# Auto-generated by wireless_autoconf (mode 0600).\n"
                     "# Set export MHI2Q_CP_MANUAL=1 to disable automatic refresh.\n");
    if (n < 0 || (size_t)n >= cap - off) return -1;
    off += (size_t)n;

    const char *pairs[][2] = {
        { "MHI2Q_CP_IE_INDEX", ie_buf },
        { "MHI2Q_CP_BT_MAC", bt_mac },
        { "MHI2Q_CP_DEVICE_ID", device_id },
        { "MHI2Q_CP_MODEL", model },
        { "MHI2Q_CP_SERIAL", serial },
        { "MHI2Q_CP_HARDWARE", hardware },
        { "MHI2Q_CP_SSID", ssid },
        { "MHI2Q_CP_PASSPHRASE", passphrase },
        { "MHI2Q_CP_CHANNEL", ch_buf },
        { "MHI2Q_CP_IP_ADDRESS", ip_addr },
        { "MHI2Q_CP_AIRPLAY_PORT", "5000" },
        { "MHI2Q_CP_RECEIVER", "stock210" },
        { "MHI2Q_CP_SOURCE_VERSION", "210.81" },
        { "MHI2Q_CP_PAIRING_DIR", "/mnt/persist/mhi2q-carplay/pairing" },
        { "OWNER_FILE", "/mnt/persist/.mhi2q_dio_generation" },
        { "MHI2Q_CP_SI_CONTROL", "/tmp/mhi2q_si_control.sock" },
        { "MHI2Q_REQUIRE_BRIDGE_QUIESCE", "1" },
        { "IAP2_VEHICLE_STATUS", "1" },
        { "IAP2_VEHICLE_SPEED", "1" },
        { "MHI2Q_CP_PAIRING_ID", pins->pairing_id[0] ? pins->pairing_id : NULL },
        { "MHI2Q_CP_IE_MONITOR_SECONDS", pins->ie_monitor[0] ? pins->ie_monitor : NULL },
        { "IAP2_VEHICLE_ENGINE", pins->vehicle_engine[0] ? pins->vehicle_engine : NULL },
    };
    for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); ++i) {
        if (!pairs[i][1]) continue;
        n = snprintf(buf + off, cap - off, "export %s='", pairs[i][0]);
        if (n < 0 || (size_t)n >= cap - off) return -1;
        off += (size_t)n;
        for (const char *p = pairs[i][1]; *p; ++p) {
            if (*p == '\'') {
                if (off + 4 >= cap) return -1;
                memcpy(buf + off, "'\\''", 4);
                off += 4;
            } else {
                if (off + 1 >= cap) return -1;
                buf[off++] = *p;
            }
        }
        if (off + 2 >= cap) return -1;
        buf[off++] = '\'';
        buf[off++] = '\n';
    }
    buf[off] = '\0';
    return (int)off;
}

static int file_matches_content(const char *path, const char *expected, size_t len)
{
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || (size_t)st.st_size != len)
        return 0;
    if ((st.st_mode & 0777) != 0600)
        return 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    char cur[4096];
    if (len > sizeof(cur)) { close(fd); return 0; }
    size_t got = 0;
    while (got < len) {
        ssize_t r = read(fd, cur + got, len - got);
        if (r <= 0) { close(fd); return 0; }
        got += (size_t)r;
    }
    close(fd);
    int eq = consttime_eq((const uint8_t *)cur, (const uint8_t *)expected, len);
    memset(cur, 0, sizeof(cur));
    return eq;
}

static int write_env_atomic(const char *path,
                            const char *bt_mac, const char *device_id,
                            int ie_index, const char *model,
                            const char *serial, const char *hardware,
                            const char *ssid, const char *passphrase,
                            int channel, const char *ip_addr,
                            const existing_pins *pins)
{
    char text[4096];
    int tlen = format_env_text(text, sizeof(text), bt_mac, device_id, ie_index,
                               model, serial, hardware, ssid, passphrase,
                               channel, ip_addr, pins);
    if (tlen < 0) { memset(text, 0, sizeof(text)); return -1; }
    /* Skip rewriting unchanged config: avoids eMMC wear and works on RO mounts. */
    if (file_matches_content(path, text, (size_t)tlen)) {
        memset(text, 0, sizeof(text));
        return 0;
    }

    char tmp[512];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid()) >= (int)sizeof(tmp)) {
        memset(text, 0, sizeof(text));
        return -1;
    }
    (void)unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) { memset(text, 0, sizeof(text)); return -1; }
    (void)fchmod(fd, 0600);
    size_t written = 0;
    int err = 0;
    while (written < (size_t)tlen) {
        ssize_t w = write(fd, text + written, (size_t)tlen - written);
        if (w <= 0) { err = 1; break; }
        written += (size_t)w;
    }
    memset(text, 0, sizeof(text));
    if (!err && fsync(fd) != 0) err = 1;
    if (close(fd) != 0) err = 1;
    if (err || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *out_path     = "/mnt/persist/mhi2q-carplay/wireless_carplay.env";
    const char *db_path      = "/mnt/persist/var/fw/persistence.sqlite";
    const char *cfg_path     = "/tmp/uaputl.cfg";
    const char *uaputl_path  = "/mnt/app/armle/sbin/uaputl";
    const char *pending_path = "/tmp/mhi2q_wifi_control.pending";

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--output") == 0 && i + 1 < argc)          out_path = argv[++i];
        else if (strcmp(argv[i], "--db") == 0 && i + 1 < argc)         db_path = argv[++i];
        else if (strcmp(argv[i], "--uaputl-cfg") == 0 && i + 1 < argc) cfg_path = argv[++i];
        else if (strcmp(argv[i], "--uaputl") == 0 && i + 1 < argc)     uaputl_path = argv[++i];
        else if (strcmp(argv[i], "--pending") == 0 && i + 1 < argc)    pending_path = argv[++i];
        else {
            fprintf(stderr, "usage: wireless_autoconf [--output PATH] [--db PATH] "
                            "[--uaputl-cfg PATH] [--uaputl PATH] [--pending PATH]\n");
            return 2;
        }
    }

    existing_pins pins;
    read_existing_env(out_path, &pins);
    if (pins.manual) {
        return 0;
    }

    char ssid[33] = {0}, psk_hex[65] = {0};
    int channel = 0;
    if (parse_uaputl_cfg(cfg_path, ssid, psk_hex, &channel) != 0) {
        fprintf(stderr, "wireless_autoconf: waiting for valid %s\n", cfg_path);
        return 75;
    }

    sqlite3 *db = NULL;
    if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        fprintf(stderr, "wireless_autoconf: cannot open %s\n", db_path);
        return 75;
    }

    char passphrase[64] = {0}, ip_addr[32] = {0};
    char db_bt_mac[18] = {0}, db_wlan_mac[18] = {0};
    int have_pass = (read_type2_string(db, KEY_PASSPHRASE, passphrase, sizeof(passphrase)) == 0);
    int have_ip   = (read_type2_string(db, KEY_IP_ADDRESS, ip_addr, sizeof(ip_addr)) == 0);
    int have_bt   = (read_type5_first_mac(db, KEY_BT_INFO, db_bt_mac) == 0);
    int have_wlan = (read_type5_first_mac(db, KEY_WLAN_INFO, db_wlan_mac) == 0);
    sqlite3_close(db);

    size_t plen = strlen(passphrase);
    if (!have_pass || plen < 8 || plen > 63 || !have_ip || !valid_ipv4(ip_addr)) {
        memset(passphrase, 0, sizeof(passphrase));
        fprintf(stderr, "wireless_autoconf: incomplete or invalid AP persistence records\n");
        return 78;
    }

    uint8_t expected_psk[32], derived_psk[32];
    if (decode_hex_bytes(psk_hex, expected_psk, 32) != 0) {
        memset(passphrase, 0, sizeof(passphrase));
        fprintf(stderr, "wireless_autoconf: malformed PSK in %s\n", cfg_path);
        return 78;
    }
    pbkdf2_hmac_sha1_32(passphrase, ssid, derived_psk);
    if (!consttime_eq(derived_psk, expected_psk, 32)) {
        memset(passphrase, 0, sizeof(passphrase));
        fprintf(stderr, "wireless_autoconf: persistence passphrase does not match uaputl PSK\n");
        return 78;
    }

    char device_id[18] = {0};
    if (pins.device_id[0]) {
        memcpy(device_id, pins.device_id, sizeof(device_id));
    } else if (discover_primary_mac(device_id) != 0) {
        memset(passphrase, 0, sizeof(passphrase));
        fprintf(stderr, "wireless_autoconf: no active primary MAC for deviceID\n");
        return 75;
    }

    char bt_mac[18] = {0};
    if (pins.bt_mac[0])       memcpy(bt_mac, pins.bt_mac, sizeof(bt_mac));
    else if (have_bt)         memcpy(bt_mac, db_bt_mac, sizeof(bt_mac));
    else if (have_wlan)       memcpy(bt_mac, db_wlan_mac, sizeof(bt_mac));
    else                      memcpy(bt_mac, device_id, sizeof(bt_mac));

    int ie_index = -1;
    if (pins.ie_index[0]) {
        ie_index = pins.ie_index[0] - '0';
    } else if (select_ie_slot(uaputl_path, pending_path, &ie_index) != 0) {
        memset(passphrase, 0, sizeof(passphrase));
        fprintf(stderr, "wireless_autoconf: cannot determine free custom IE slot via %s\n",
                uaputl_path);
        return 75;
    }

    const char *model    = pins.model[0]    ? pins.model    : "MHI2Q";
    const char *hardware = pins.hardware[0] ? pins.hardware : "MHI2Q";
    char serial_buf[64];
    if (pins.serial[0]) {
        snprintf(serial_buf, sizeof(serial_buf), "%s", pins.serial);
    } else {
        char flat[13];
        int j = 0;
        for (int i = 0; bt_mac[i] && j < 12; ++i)
            if (bt_mac[i] != ':') flat[j++] = bt_mac[i];
        flat[j] = '\0';
        snprintf(serial_buf, sizeof(serial_buf), "MHI2Q-%s", flat);
    }

    int rc = write_env_atomic(out_path, bt_mac, device_id, ie_index,
                              model, serial_buf, hardware,
                              ssid, passphrase, channel, ip_addr, &pins);
    memset(passphrase, 0, sizeof(passphrase));
    if (rc != 0) {
        fprintf(stderr, "wireless_autoconf: failed to write %s\n", out_path);
        return 1;
    }
    fprintf(stderr, "wireless_autoconf: wrote %s (channel=%d ip=%s ie_index=%d device_id=%s bt_mac=%s)\n",
            out_path, channel, ip_addr, ie_index, device_id, bt_mac);
    return 0;
}
