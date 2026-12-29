/* Closed ZIP dialect. Reconstruct the only allowed headers and manifest.
 * No general extractor, archive-defined paths, decompression or JSON parser. */
#include "package.h"
#include "digest.h"
#include "monocypher-ed25519.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <zlib.h>

struct member {
    const char *name;
    size_t size;
    unsigned long crc;
    off_t local;
};

static void put(unsigned char *dst, unsigned long value, int n)
{
    while (n--) {
        *dst++ = (unsigned char)value;
        value >>= 8;
    }
}

static int match(int fd, off_t *at, const void *expected, size_t n)
{
    unsigned char b[128];
    if (n > sizeof(b) || pread(fd, b, n, *at) != (ssize_t)n || memcmp(b, expected, n)) return -1;
    *at += n;
    return 0;
}

static int header(int fd, off_t *at, struct member *m, int central)
{
    unsigned char b[46] = {0}, *p = b + (central ? 6 : 4);
    size_t n = strlen(m->name);
    put(b, central ? 0x02014b50 : 0x04034b50, 4);
    if (central) {
        put(b+4, 0x0314, 2);
        put(b+38, 0100600UL << 16, 4);
        put(b+42, m->local, 4);
    }
    put(p, 20, 2);
    put(p+8, 33, 2); /* 1980-01-01 */
    put(p+10, m->crc, 4);
    put(p+14, m->size, 4);
    put(p+18, m->size, 4);
    put(p+22, n, 2);
    return match(fd, at, b, central ? 46 : 30) || match(fd, at, m->name, n);
}

static int member(int fd, off_t *at, struct member *m, unsigned char *dst)
{
    unsigned char buf[8192];
    off_t offset = *at + 30 + strlen(m->name);
    size_t done = 0;
    m->local = *at;
    m->crc = crc32(0, Z_NULL, 0);
    while (done < m->size) {
        size_t n = m->size - done;
        if (n > sizeof(buf)) n = sizeof(buf);
        if (pread(fd, buf, n, offset + done) != (ssize_t)n) return -1;
        m->crc = crc32(m->crc, buf, (unsigned)n);
        if (dst) memcpy(dst+done, buf, n);
        done += n;
    }
    if (header(fd, at, m, 0)) return -1;
    *at += m->size;
    return 0;
}

int package_check(int fd, size_t bytes, const unsigned char public_key[32],
                  const char profile[65], const struct tx_state *base, struct plan *plan)
{
    static const char format[] =
        "{\"engine\":1,\"from\":\"%s\",\"from_sha256\":\"%s\",\"profile\":\"%s\","
        "\"role\":\"flag_atlas.rgba\",\"sha256\":\"%s\",\"size\":%d,\"to\":\"%s\"}\n";
    struct member m[] = {
        {"mod/update/manifest.json", 0, 0, 0},
        {"mod/update/manifest.sig", 64, 0, 0},
        {"mod/carplay/root/mnt/app/root/hooks/flag_atlas.rgba", TX_BYTES, 0, 0}
    };
    unsigned char data[512], sig[64], end[22] = {0};
    char expected[512], current[65], archive[65];
    off_t at = 0, central;
    unsigned sequence;
    int i, len;
    if (bytes <= TX_BYTES || bytes > TX_BYTES+2048 ||
        sscanf(base->version, "atlas-%8u", &sequence) != 1 || !sequence || sequence >= 99999999)
        return -1;
    snprintf(current, sizeof(current), "atlas-%u", sequence);
    if (strcmp(current, base->version)) return -1;
    snprintf(plan->target, sizeof(plan->target), "atlas-%u", sequence+1);
    /* All three hashes have exactly 64 lowercase hex characters. */
    len = snprintf(expected, sizeof(expected), format, current, base->hash,
                   profile, base->hash, TX_BYTES, plan->target);
    if (len <= 0 || (size_t)len >= sizeof(expected) || digest_fd(fd, 0, bytes, archive)) return -1;
    m[0].size = (size_t)len;
    if (member(fd, &at, m, data) || member(fd, &at, m+1, sig) ||
        crypto_ed25519_check(sig, public_key, data, m[0].size) ||
        member(fd, &at, m+2, NULL)) return -1;
    plan->offset = at - TX_BYTES;
    central = at;
    for (i = 0; i < 3; ++i)
        if (header(fd, &at, &m[i], 1)) return -1;
    put(end, 0x06054b50, 4);
    put(end+8, 3, 2);
    put(end+10, 3, 2);
    put(end+12, at-central, 4);
    put(end+16, central, 4);
    if (match(fd, &at, end, sizeof(end)) || (size_t)at != bytes ||
        digest_fd(fd, plan->offset, TX_BYTES, plan->hash) || !strcmp(base->hash, plan->hash) ||
        snprintf(expected, sizeof(expected), format, current, base->hash,
                 profile, plan->hash, TX_BYTES, plan->target) != len ||
        memcmp(expected, data, m[0].size) || digest_fd(fd, 0, bytes, plan->archive) ||
        strcmp(archive, plan->archive)) return -1;
    return 0;
}
