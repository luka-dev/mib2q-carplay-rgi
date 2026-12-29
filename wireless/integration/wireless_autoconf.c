/* Autonomous per-unit Wireless CarPlay environment generator.
 *
 * Reads live AP settings from /mnt/persist/var/fw/persistence.sqlite (read-only)
 * and /tmp/uaputl.cfg, verifies PBKDF2-HMAC-SHA1(passphrase, SSID) == PSK,
 * derives Device ID from uap0, reads the controller BD_ADDR exported by btstack,
 * and selects a free custom-IE slot via uaputl (respecting the
 * fail-closed /tmp/carplay_wifi_control.pending marker), preserves explicit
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
#define KEY_IP_ADDRESS 62
#define CONMAN_PARTITION 0x3F57B91DLL
#define CONMAN_KEY_WLAN 2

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

static int has_disallowed_ctl(const char *s, size_t n, int allow_ws)
{
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (allow_ws && (c == '\t' || c == '\n' || c == '\r')) continue;
        if (c < 0x20 || c == 0x7f) return 1;
    }
    return 0;
}

static int has_control_chars(const char *s, size_t n)
{
    return has_disallowed_ctl(s, n, 0);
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

static void erase_buf(void *p, size_t n)
{
    volatile uint8_t *vp = (volatile uint8_t *)p;
    while (n--) *vp++ = 0;
}

static int consttime_eq(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < n; ++i) diff |= (uint8_t)(a[i] ^ b[i]);
    return diff == 0;
}

/* Verify candidate WPA2 passphrase against expected PBKDF2-HMAC-SHA1 PSK.
 * Returns 1 on match (sets *have_pass = 1, copies into out_pass),
 * 0 if syntactically valid (sets *have_pass = 1) but mismatched, or -1 if invalid. */
static int try_passphrase_candidate(const char *candidate, const char *ssid,
                                    const uint8_t expected_psk[32],
                                    char out_pass[64], int *have_pass)
{
    if (!candidate || !candidate[0]) return -1;
    size_t len = strlen(candidate);
    if (len < 8 || len > 63 || has_control_chars(candidate, len)) return -1;
    *have_pass = 1;
    uint8_t derived_psk[32];
    pbkdf2_hmac_sha1_32(candidate, ssid, derived_psk);
    int matched = consttime_eq(derived_psk, expected_psk, 32);
    erase_buf(derived_psk, sizeof(derived_psk));
    if (matched) {
        memcpy(out_pass, candidate, len + 1);
        return 1;
    }
    return 0;
}

/* ---- Existing env reader -------------------------------------------------- */

typedef struct {
    int manual;
    char ie_index[8];
    char model[64];
    char serial[64];
    char hardware[64];
    char pairing_id[256];
    char ie_monitor[16];
    char vehicle_engine[32];
    char vehicle_display_name[64];
    char maps_display_name[64];
    char allow_eu_channels[16];
    char passphrase[64];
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

static int key_eq(const char *p, size_t klen, const char *name)
{
    size_t n = strlen(name);
    return klen == n && memcmp(p, name, n) == 0;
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
        if ((key_eq(p, klen, "CP_MANUAL") || key_eq(p, klen, "MHI2Q_CP_MANUAL")) &&
            strcmp(val, "1") == 0)
            pins->manual = 1;
        else if ((key_eq(p, klen, "CP_IE_INDEX") || key_eq(p, klen, "MHI2Q_CP_IE_INDEX")) &&
                 strlen(val) == 1 && val[0] >= '0' && val[0] <= '3')
            copy_bounded(pins->ie_index, sizeof(pins->ie_index), val);
        else if (key_eq(p, klen, "CP_MODEL") || key_eq(p, klen, "MHI2Q_CP_MODEL"))
            copy_bounded(pins->model, sizeof(pins->model), val);
        else if (key_eq(p, klen, "CP_SERIAL") || key_eq(p, klen, "MHI2Q_CP_SERIAL"))
            copy_bounded(pins->serial, sizeof(pins->serial), val);
        else if (key_eq(p, klen, "CP_HARDWARE") || key_eq(p, klen, "MHI2Q_CP_HARDWARE"))
            copy_bounded(pins->hardware, sizeof(pins->hardware), val);
        else if (key_eq(p, klen, "CP_PAIRING_ID") || key_eq(p, klen, "MHI2Q_CP_PAIRING_ID"))
            copy_bounded(pins->pairing_id, sizeof(pins->pairing_id), val);
        else if (key_eq(p, klen, "CP_IE_MONITOR_SECONDS") || key_eq(p, klen, "MHI2Q_CP_IE_MONITOR_SECONDS"))
            copy_bounded(pins->ie_monitor, sizeof(pins->ie_monitor), val);
        else if (key_eq(p, klen, "IAP2_VEHICLE_ENGINE"))
            copy_bounded(pins->vehicle_engine, sizeof(pins->vehicle_engine), val);
        else if (key_eq(p, klen, "CP_VEHICLE_DISPLAY_NAME")) {
            size_t vlen = strlen(val);
            if (vlen > 0 && vlen < sizeof(pins->vehicle_display_name) && !has_control_chars(val, vlen))
                copy_bounded(pins->vehicle_display_name, sizeof(pins->vehicle_display_name), val);
        } else if (key_eq(p, klen, "IAP2_MAPS_DISPLAY_NAME")) {
            size_t vlen = strlen(val);
            if (vlen > 0 && vlen < sizeof(pins->maps_display_name) && !has_control_chars(val, vlen))
                copy_bounded(pins->maps_display_name, sizeof(pins->maps_display_name), val);
        } else if (key_eq(p, klen, "CP_ALLOW_EU_CHANNELS"))
            copy_bounded(pins->allow_eu_channels, sizeof(pins->allow_eu_channels), val);
        else if (key_eq(p, klen, "CP_PASSPHRASE")) {
            size_t plen = strlen(val);
            if (plen >= 8 && plen <= 63 && !has_control_chars(val, plen))
                copy_bounded(pins->passphrase, sizeof(pins->passphrase), val);
        }
        erase_buf(val, sizeof(val));
    }
    erase_buf(line, sizeof(line));
    fclose(f);
}

/* ---- SQLite persistence reader -------------------------------------------- */

static int read_type2_blob(sqlite3 *db, int64_t partition, int key,
                           char *out, size_t cap, int allow_ws_ctl)
{
    static const char *sql =
        "SELECT d.type, d.value FROM \"persistence-data\" d "
        "JOIN \"persistence-partitions\" p ON p.id = d.partition "
        "WHERE p.name = ? AND d.key = ?";
    sqlite3_stmt *st = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);
    if (rc != SQLITE_OK) {
        return (rc == SQLITE_BUSY || rc == SQLITE_LOCKED) ? -2 : -1;
    }
    sqlite3_bind_int64(st, 1, partition);
    sqlite3_bind_int(st, 2, key);
    int ok = -1;
    int step_rc = sqlite3_step(st);
    if (step_rc == SQLITE_ROW) {
        int typ = sqlite3_column_int(st, 0);
        const uint8_t *blob = (const uint8_t *)sqlite3_column_blob(st, 1);
        int blen = sqlite3_column_bytes(st, 1);
        if (typ == 2 && blob && blen >= 3 && blob[0] == 0) {
            size_t slen = ((size_t)blob[1] << 8) | (size_t)blob[2];
            if (slen == (size_t)blen - 3 && slen < cap &&
                !memchr(blob + 3, '\0', slen) &&
                !has_disallowed_ctl((const char *)(blob + 3), slen, allow_ws_ctl)) {
                memcpy(out, blob + 3, slen);
                out[slen] = '\0';
                ok = 0;
            }
        }
    } else if (step_rc == SQLITE_BUSY || step_rc == SQLITE_LOCKED) {
        ok = -2;
    }
    sqlite3_finalize(st);
    return ok;
}

static int read_type2_string(sqlite3 *db, int64_t partition, int key, char *out, size_t cap)
{
    return read_type2_blob(db, partition, key, out, cap, 0);
}

/* ---- Minimal ConMan JSON parser (0x3F57B91D key=2) ------------------------ */

typedef struct {
    int has_record;
    int has_wlan_active;
    int wlan_active;
    int has_ap_active;
    int ap_active;
    int has_key0;
    int busy;
    char key0[128];
} conman_wlan_state;

static void skip_json_ws(const char **p)
{
    while (**p == ' ' || **p == '\t' || **p == '\n' || **p == '\r') ++(*p);
}

static int parse_hex4(const char *p, unsigned *out)
{
    unsigned v = 0;
    for (int i = 0; i < 4; ++i) {
        int d = hex_val(p[i]);
        if (d < 0) return -1;
        v = (v << 4) | (unsigned)d;
    }
    *out = v;
    return 0;
}

/* Parse a JSON string starting at *p ('"'). If out is NULL, validates and skips. */
static int parse_json_string(const char **p, char *out, size_t cap)
{
    const char *s = *p;
    if (*s != '"') return -1;
    ++s;
    size_t o = 0;
    while (*s && *s != '"') {
        unsigned char c = (unsigned char)*s++;
        if (c < 0x20) return -1;
        if (c == '\\') {
            char esc = *s++;
            if (!esc) return -1;
            if (esc == 'u') {
                unsigned cp = 0;
                if (parse_hex4(s, &cp) != 0 || cp == 0) return -1;
                s += 4;
                if (cp < 0x80) {
                    if (out) { if (o + 1 >= cap) return -1; out[o++] = (char)cp; }
                } else if (cp < 0x800) {
                    if (out) {
                        if (o + 2 >= cap) return -1;
                        out[o++] = (char)(0xC0 | (cp >> 6));
                        out[o++] = (char)(0x80 | (cp & 0x3F));
                    }
                } else {
                    if (out) {
                        if (o + 3 >= cap) return -1;
                        out[o++] = (char)(0xE0 | (cp >> 12));
                        out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                        out[o++] = (char)(0x80 | (cp & 0x3F));
                    }
                }
                continue;
            }
            char mapped;
            switch (esc) {
            case '"':  mapped = '"'; break;
            case '\\': mapped = '\\'; break;
            case '/':  mapped = '/'; break;
            case 'b':  mapped = '\b'; break;
            case 'f':  mapped = '\f'; break;
            case 'n':  mapped = '\n'; break;
            case 'r':  mapped = '\r'; break;
            case 't':  mapped = '\t'; break;
            default:   return -1;
            }
            if (out) { if (o + 1 >= cap) return -1; out[o++] = mapped; }
        } else if (out) {
            if (o + 1 >= cap) return -1;
            out[o++] = (char)c;
        }
    }
    if (*s != '"') return -1;
    if (out) out[o] = '\0';
    *p = s + 1;
    return 0;
}

static int parse_json_bool(const char **p, int *val)
{
    if (strncmp(*p, "true", 4) == 0 && !isalnum((unsigned char)(*p)[4]) && (*p)[4] != '_') {
        *val = 1; *p += 4; return 0;
    }
    if (strncmp(*p, "false", 5) == 0 && !isalnum((unsigned char)(*p)[5]) && (*p)[5] != '_') {
        *val = 0; *p += 5; return 0;
    }
    return -1;
}

static int skip_json_value(const char **p)
{
    skip_json_ws(p);
    char c = **p;
    if (c == '"') return parse_json_string(p, NULL, 0);
    if (c == '{' || c == '[') {
        char close_ch = (c == '{') ? '}' : ']';
        ++(*p);
        skip_json_ws(p);
        if (**p == close_ch) { ++(*p); return 0; }
        while (**p) {
            if (c == '{') {
                skip_json_ws(p);
                if (parse_json_string(p, NULL, 0) != 0) return -1;
                skip_json_ws(p);
                if (**p != ':') return -1;
                ++(*p);
            }
            if (skip_json_value(p) != 0) return -1;
            skip_json_ws(p);
            if (**p == ',') { ++(*p); continue; }
            if (**p == close_ch) { ++(*p); return 0; }
            return -1;
        }
        return -1;
    }
    if (strncmp(*p, "true", 4) == 0)  { *p += 4; return 0; }
    if (strncmp(*p, "false", 5) == 0) { *p += 5; return 0; }
    if (strncmp(*p, "null", 4) == 0)  { *p += 4; return 0; }
    if (c == '-' || (c >= '0' && c <= '9')) {
        if (**p == '-') ++(*p);
        if (!isdigit((unsigned char)**p)) return -1;
        while (isdigit((unsigned char)**p)) ++(*p);
        if (**p == '.') {
            ++(*p);
            if (!isdigit((unsigned char)**p)) return -1;
            while (isdigit((unsigned char)**p)) ++(*p);
        }
        if (**p == 'e' || **p == 'E') {
            ++(*p);
            if (**p == '+' || **p == '-') ++(*p);
            if (!isdigit((unsigned char)**p)) return -1;
            while (isdigit((unsigned char)**p)) ++(*p);
        }
        return 0;
    }
    return -1;
}

static int parse_wlanap_object(const char **p, conman_wlan_state *st)
{
    skip_json_ws(p);
    if (**p != '{') return -1;
    ++(*p);
    skip_json_ws(p);
    if (**p == '}') { ++(*p); return 0; }
    while (**p) {
        char k[64];
        skip_json_ws(p);
        if (parse_json_string(p, k, sizeof(k)) != 0) return -1;
        skip_json_ws(p);
        if (**p != ':') return -1;
        ++(*p);
        skip_json_ws(p);
        if (strcmp(k, "Active") == 0) {
            int b = 0;
            if (parse_json_bool(p, &b) != 0) return -1;
            st->has_ap_active = 1;
            st->ap_active = b;
        } else if (strcmp(k, "Key0") == 0) {
            if (parse_json_string(p, st->key0, sizeof(st->key0)) == 0)
                st->has_key0 = 1;
            else if (skip_json_value(p) != 0)
                return -1;
        } else if (skip_json_value(p) != 0) {
            return -1;
        }
        skip_json_ws(p);
        if (**p == ',') { ++(*p); continue; }
        if (**p == '}') { ++(*p); return 0; }
        return -1;
    }
    return -1;
}

static void parse_conman_wlan_json(sqlite3 *db, conman_wlan_state *st)
{
    memset(st, 0, sizeof(*st));
    char json[4096];
    int brc = read_type2_blob(db, CONMAN_PARTITION, CONMAN_KEY_WLAN,
                              json, sizeof(json), 1);
    if (brc != 0) {
        if (brc == -2) st->busy = 1;
        return;
    }
    const char *p = json;
    skip_json_ws(&p);
    if (*p != '{') { erase_buf(json, sizeof(json)); return; }
    ++p;
    skip_json_ws(&p);
    if (*p == '}') { st->has_record = 1; erase_buf(json, sizeof(json)); return; }
    while (*p) {
        char k[64];
        skip_json_ws(&p);
        if (parse_json_string(&p, k, sizeof(k)) != 0) break;
        skip_json_ws(&p);
        if (*p != ':') break;
        ++p;
        skip_json_ws(&p);
        if (strcmp(k, "WLANActive") == 0) {
            int b = 0;
            if (parse_json_bool(&p, &b) != 0) break;
            st->has_wlan_active = 1;
            st->wlan_active = b;
        } else if (strcmp(k, "WLANAP") == 0) {
            if (parse_wlanap_object(&p, st) != 0) break;
        } else if (skip_json_value(&p) != 0) {
            break;
        }
        skip_json_ws(&p);
        if (*p == ',') { ++p; continue; }
        if (*p == '}') { st->has_record = 1; break; }
        break;
    }
    erase_buf(json, sizeof(json));
    if (!st->has_record) erase_buf(st, sizeof(*st));
}

/* ---- /tmp/uaputl.cfg parser ----------------------------------------------- */

static int parse_uaputl_cfg(const char *path,
                            char ssid[33], char psk_hex[65], int *channel,
                            int *broadcast_ssid)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int got_ssid = 0, got_psk = 0, got_ch = 0;
    if (broadcast_ssid) *broadcast_ssid = -1;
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
            /* In Channel=11,4 the second field is the uaputl mode. CarPlay needs only the primary channel. */
            if (!end || end == val || (*end != '\0' && *end != ',') || ch < 1 || ch > 13) {
                fclose(f);
                return -1;
            }
            *channel = (int)ch;
            ++got_ch;
        } else if (broadcast_ssid && klen == 13 && memcmp(p, "BroadcastSSID", 13) == 0) {
            char *end = NULL;
            long bs = strtol(val, &end, 10);
            if (end && *end == '\0' && (bs == 0 || bs == 1)) {
                *broadcast_ssid = (int)bs;
            }
        }
    }
    fclose(f);
    return (got_ssid == 1 && got_psk == 1 && got_ch == 1) ? 0 : -1;
}

/* The graft writes exactly one display-order address, including a newline.
 * A missing/partial export is normal while the Bluetooth controller boots. */
static int read_bt_address(const char *path, char out[18])
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char text[19];
    size_t n = fread(text, 1, sizeof(text), f);
    int error = ferror(f);
    fclose(f);
    if (error || n != 18 || text[17] != '\n') return -1;
    text[17] = '\0';
    if (parse_and_format_mac(text, out) != 0 ||
        strcmp(out, "00:00:00:00:00:00") == 0 ||
        strcmp(out, "FF:FF:FF:FF:FF:FF") == 0) return -1;
    return 0;
}

static int discover_ap_mac(char out[18])
{
#ifndef __QNXNTO__
    const char *override = getenv("CARPLAY_AUTOCONF_DEVICE_ID");
    if (override && *override) return parse_and_format_mac(override, out);
#endif

    struct ifaddrs *list = NULL;
    if (getifaddrs(&list) != 0 || !list) return -1;
    int found = -1;
    for (struct ifaddrs *ia = list; ia; ia = ia->ifa_next) {
        if (strcmp(ia->ifa_name, "uap0") != 0 ||
            !(ia->ifa_flags & IFF_UP) || !ia->ifa_addr) continue;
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

static int discover_ap_ipv4(char *out, size_t cap)
{
    struct ifaddrs *list = NULL;
    if (getifaddrs(&list) != 0 || !list) return -1;
    int found = -1;
    for (struct ifaddrs *ia = list; ia; ia = ia->ifa_next) {
        if (strcmp(ia->ifa_name, "uap0") != 0 ||
            !(ia->ifa_flags & IFF_UP) || !ia->ifa_addr ||
            ia->ifa_addr->sa_family != AF_INET) continue;
        const struct sockaddr_in *sin = (const struct sockaddr_in *)ia->ifa_addr;
        char buf[INET_ADDRSTRLEN];
        if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf)) &&
            valid_ipv4(buf) && strlen(buf) < cap) {
            copy_bounded(out, cap, buf);
            found = 0;
            break;
        }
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
                     "# Set export CP_MANUAL=1 to disable automatic refresh.\n");
    if (n < 0 || (size_t)n >= cap - off) return -1;
    off += (size_t)n;

    const char *pairs[][2] = {
        { "CP_IE_INDEX", ie_buf },
        { "CP_BT_MAC", bt_mac },
        { "CP_DEVICE_ID", device_id },
        { "CP_MODEL", model },
        { "CP_SERIAL", serial },
        { "CP_HARDWARE", hardware },
        { "CP_SSID", ssid },
        { "CP_PASSPHRASE", passphrase },
        { "CP_CHANNEL", ch_buf },
        { "CP_ALLOW_EU_CHANNELS", (channel >= 12) ? "1"
            : (pins->allow_eu_channels[0] ? pins->allow_eu_channels : NULL) },
        { "CP_IP_ADDRESS", ip_addr },
        { "CP_PAIRING_ID", pins->pairing_id[0] ? pins->pairing_id : NULL },
        { "CP_IE_MONITOR_SECONDS", pins->ie_monitor[0] ? pins->ie_monitor : NULL },
        { "IAP2_VEHICLE_ENGINE", pins->vehicle_engine[0] ? pins->vehicle_engine : NULL },
        { "CP_VEHICLE_DISPLAY_NAME", pins->vehicle_display_name[0] ? pins->vehicle_display_name : NULL },
        { "IAP2_MAPS_DISPLAY_NAME", pins->maps_display_name[0] ? pins->maps_display_name : NULL },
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
    /* O_NONBLOCK|O_NOCTTY: a FIFO or tty symlink at this path must not stall or attach. */
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOCTTY);
    if (fd < 0) return 0;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || (size_t)st.st_size != len ||
        (st.st_mode & 0777) != 0600) {
        close(fd);
        return 0;
    }
    char cur[4096];
    if (len > sizeof(cur)) { close(fd); return 0; }
    size_t got = 0;
    while (got < len) {
        ssize_t r = read(fd, cur + got, len - got);
        if (r <= 0) { erase_buf(cur, sizeof(cur)); close(fd); return 0; }
        got += (size_t)r;
    }
    close(fd);
    int eq = consttime_eq((const uint8_t *)cur, (const uint8_t *)expected, len);
    erase_buf(cur, sizeof(cur));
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
    if (tlen < 0) { erase_buf(text, sizeof(text)); return -1; }
    /* Skip rewriting unchanged config: avoids eMMC wear and works on RO mounts. */
    if (file_matches_content(path, text, (size_t)tlen)) {
        erase_buf(text, sizeof(text));
        return 1;
    }

    char tmp[512];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid()) >= (int)sizeof(tmp)) {
        erase_buf(text, sizeof(text));
        return -1;
    }
    (void)unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) { erase_buf(text, sizeof(text)); return -1; }
    (void)fchmod(fd, 0600);
    size_t written = 0;
    int err = 0;
    while (written < (size_t)tlen) {
        ssize_t w = write(fd, text + written, (size_t)tlen - written);
        if (w <= 0) { err = 1; break; }
        written += (size_t)w;
    }
    erase_buf(text, sizeof(text));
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
    const char *out_path     = "/mnt/persist/carplay/wireless_carplay.env";
    const char *db_path      = "/mnt/persist/var/fw/persistence.sqlite";
    const char *cfg_path     = "/tmp/uaputl.cfg";
    const char *uaputl_path  = "/mnt/app/armle/sbin/uaputl";
    const char *pending_path = "/tmp/carplay_wifi_control.pending";
    const char *bt_path      = "/tmp/carplay_bdaddr";
    int install_cache        = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--output") == 0 && i + 1 < argc)          out_path = argv[++i];
        else if (strcmp(argv[i], "--db") == 0 && i + 1 < argc)         db_path = argv[++i];
        else if (strcmp(argv[i], "--uaputl-cfg") == 0 && i + 1 < argc) cfg_path = argv[++i];
        else if (strcmp(argv[i], "--uaputl") == 0 && i + 1 < argc)     uaputl_path = argv[++i];
        else if (strcmp(argv[i], "--pending") == 0 && i + 1 < argc)    pending_path = argv[++i];
        else if (strcmp(argv[i], "--bt-address") == 0 && i + 1 < argc) bt_path = argv[++i];
        else if (strcmp(argv[i], "--install-cache") == 0)              install_cache = 1;
        else {
            fprintf(stderr, "usage: wireless_autoconf [--output PATH] [--db PATH] "
                            "[--uaputl-cfg PATH] [--uaputl PATH] [--pending PATH] "
                            "[--bt-address PATH] [--install-cache]\n");
            return 2;
        }
    }

    existing_pins pins;
    read_existing_env(out_path, &pins);
    if (pins.manual) {
        erase_buf(&pins, sizeof(pins));
        return 0;
    }

    sqlite3 *db = NULL;
    if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        erase_buf(&pins, sizeof(pins));
        fprintf(stderr, "wireless_autoconf: cannot open %s\n", db_path);
        return 75;
    }
    sqlite3_busy_timeout(db, 1000);

    conman_wlan_state cm;
    parse_conman_wlan_json(db, &cm);
    if (cm.has_record &&
        ((cm.has_wlan_active && !cm.wlan_active) ||
         (cm.has_ap_active && !cm.ap_active))) {
        sqlite3_close(db);
        erase_buf(&cm, sizeof(cm));
        erase_buf(&pins, sizeof(pins));
        fprintf(stderr, "wireless_autoconf: Wi-Fi AP disabled in persistence\n");
        return 76;
    }

    char ssid[33] = {0}, psk_hex[65] = {0};
    int channel = 0, broadcast_ssid = -1;
    if (parse_uaputl_cfg(cfg_path, ssid, psk_hex, &channel, &broadcast_ssid) != 0) {
        sqlite3_close(db);
        erase_buf(&cm, sizeof(cm));
        erase_buf(&pins, sizeof(pins));
        fprintf(stderr, "wireless_autoconf: waiting for valid %s\n", cfg_path);
        return 75;
    }
    if (broadcast_ssid == 0) {
        fprintf(stderr,
                "wireless_autoconf: WARN: %s has BroadcastSSID=0 (hidden SSID); "
                "enable SSID broadcast in MMI Wi-Fi settings for Wireless CarPlay\n",
                cfg_path);
    }

    uint8_t expected_psk[32];
    if (decode_hex_bytes(psk_hex, expected_psk, 32) != 0) {
        sqlite3_close(db);
        erase_buf(&cm, sizeof(cm));
        erase_buf(&pins, sizeof(pins));
        fprintf(stderr, "wireless_autoconf: malformed PSK in %s\n", cfg_path);
        return 78;
    }

    char passphrase[64] = {0}, ip_addr[32] = {0};
    int have_pass = 0, psk_matched = 0;

    /* ConMan's primary AP passphrase lives in flushed 0x3F57B91D key=2 JSON ("WLANAP"."Key0");
     * 0x01B800E1 key=39 is write-only with flush=0 and can be stale or missing on disk. */
    int db_busy = cm.busy;
    if (cm.has_key0 &&
        try_passphrase_candidate(cm.key0, ssid, expected_psk, passphrase, &have_pass) == 1) {
        psk_matched = 1;
    }
    erase_buf(&cm, sizeof(cm));

    if (!psk_matched) {
        char legacy_pass[64] = {0};
        int lrc = read_type2_string(db, AP_PARTITION, KEY_PASSPHRASE,
                                    legacy_pass, sizeof(legacy_pass));
        if (lrc == -2) db_busy = 1;
        if (lrc == 0 &&
            try_passphrase_candidate(legacy_pass, ssid, expected_psk, passphrase, &have_pass) == 1) {
            psk_matched = 1;
        }
        erase_buf(legacy_pass, sizeof(legacy_pass));
    }

    int ip_rc = read_type2_string(db, AP_PARTITION, KEY_IP_ADDRESS,
                                  ip_addr, sizeof(ip_addr));
    if (ip_rc == -2) db_busy = 1;
    int have_ip = (ip_rc == 0 && valid_ipv4(ip_addr));
    sqlite3_close(db);
    if (!have_ip) {
        have_ip = (discover_ap_ipv4(ip_addr, sizeof(ip_addr)) == 0);
    }

    /* Fall back to cached CP_PASSPHRASE in wireless_carplay.env when DB records are
     * unflushed or transiently busy, provided PBKDF2 matches the live uaputl PSK. */
    if (!psk_matched &&
        try_passphrase_candidate(pins.passphrase, ssid, expected_psk, passphrase, &have_pass) == 1) {
        psk_matched = 1;
    }
    erase_buf(pins.passphrase, sizeof(pins.passphrase));

    if (!have_pass || !have_ip) {
        erase_buf(passphrase, sizeof(passphrase));
        erase_buf(&pins, sizeof(pins));
        if (db_busy) {
            fprintf(stderr, "wireless_autoconf: %s temporarily busy\n", db_path);
            return 75;
        }
        fprintf(stderr, "wireless_autoconf: incomplete or invalid AP persistence records\n");
        return 78;
    }
    if (!psk_matched) {
        erase_buf(passphrase, sizeof(passphrase));
        erase_buf(&pins, sizeof(pins));
        fprintf(stderr, "wireless_autoconf: persistence passphrase does not match uaputl PSK\n");
        return 78;
    }

    char device_id[18];
    if (discover_ap_mac(device_id) != 0 ||
        strcmp(device_id, "00:00:00:00:00:00") == 0 ||
        strcmp(device_id, "FF:FF:FF:FF:FF:FF") == 0 ||
        strcmp(device_id, "00:05:04:03:02:01") == 0) {
        erase_buf(passphrase, sizeof(passphrase));
        erase_buf(&pins, sizeof(pins));
        fprintf(stderr, "wireless_autoconf: waiting for a valid uap0 Device ID\n");
        return 75;
    }

    char bt_mac[18];
    /* Marvell SD8787 combo Wi-Fi/BT legitimately assigns the same MAC to uap0
     * and the Bluetooth controller (observed live on MU1316: 2C:DC:AD:56:64:3E),
     * so bt_mac == device_id is valid.  During pre-reboot installation on stock
     * btstack (--install-cache), /tmp/carplay_bdaddr does not exist yet; allow
     * provisional uap0 MAC so CP_PASSPHRASE is cached before first CarPlay boot. */
    if (read_bt_address(bt_path, bt_mac) != 0) {
        if (!install_cache) {
            erase_buf(passphrase, sizeof(passphrase));
            erase_buf(&pins, sizeof(pins));
            fprintf(stderr, "wireless_autoconf: waiting for the controller Bluetooth address\n");
            return 75;
        }
        memcpy(bt_mac, device_id, sizeof(bt_mac));
    }

    int ie_index = -1;
    if (pins.ie_index[0]) {
        ie_index = pins.ie_index[0] - '0';
    } else if (select_ie_slot(uaputl_path, pending_path, &ie_index) != 0) {
        erase_buf(passphrase, sizeof(passphrase));
        erase_buf(&pins, sizeof(pins));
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
    erase_buf(passphrase, sizeof(passphrase));
    erase_buf(&pins, sizeof(pins));
    if (rc < 0) {
        fprintf(stderr, "wireless_autoconf: failed to write %s\n", out_path);
        return 1;
    }
    fprintf(stderr, "wireless_autoconf: %s %s (channel=%d ip=%s ie_index=%d device_id=%s bt_mac=%s)\n",
            rc == 1 ? "unchanged" : "wrote",
            out_path, channel, ip_addr, ie_index, device_id, bt_mac);
    return 0;
}
