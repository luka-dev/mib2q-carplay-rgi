#ifndef CARPLAY_WIRELESS_STOCK210_PROFILE_H
#define CARPLAY_WIRELESS_STOCK210_PROFILE_H
/* Address profile of the unit's stock AirPlay 210.81 receiver.
 *
 * The receiver is the same code on every MHI2Q train, but its functions sit at
 * different addresses (US/ER/JP, CN K1004 and CN P1404 are three layouts). The
 * installer locates them in the unit's own libairplay.so and writes this file;
 * the hook then checks the pinned instruction bytes at those addresses before
 * it touches the receiver. Without a valid file the hook leaves the receiver alone.
 *
 * Text format, one item per line:
 *   airplay210-profile 1
 *   sha256=<64 hex>              informational
 *   fp=0x<addr>                  one per cp210_fingerprints[] entry, same order
 *   callsite_srcvers=0x<addr>    return address of the srcvers TXTRecordSetValue call
 */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef CP210_PROFILE_PATH
#define CP210_PROFILE_PATH "/mnt/app/root/hooks/airplay210.profile"
#endif
#define CP210_PROFILE_MAGIC "airplay210-profile 1"
#define CP210_PROFILE_MAX_FP 32
#define CP210_PROFILE_MAX_TEXT 4096
/* The receiver's text segment is well under 1 MiB on every inspected build. */
#define CP210_PROFILE_ADDR_LIMIT 0x200000u

/* Identifier of the srcvers call site: its return address in the US/ER/JP layout.
 * The address the hook compares against always comes from the profile. */
#define CP210_REF_CALLSITE_SRCVERS 0x211ccu

struct cp210_profile {
    size_t count;
    uint32_t fp[CP210_PROFILE_MAX_FP];
    uint32_t callsite_srcvers;
};

static inline int cp210_profile_addr(const char *text, size_t length, uint32_t *out)
{
    char digits[12];
    char *end;
    unsigned long value;
    if (length < 3 || length >= sizeof(digits) || text[0] != '0' || text[1] != 'x') return 0;
    memcpy(digits, text, length);
    digits[length] = 0;
    value = strtoul(digits + 2, &end, 16);
    if (*end || !value || value >= CP210_PROFILE_ADDR_LIMIT || (value & 3u)) return 0;
    *out = (uint32_t)value;
    return 1;
}

/* Strict: any unknown line, bad address or wrong entry count rejects the file. */
static inline int cp210_profile_parse(const char *text, size_t length, size_t expected,
                                      struct cp210_profile *out)
{
    size_t at = 0, line_no = 0;
    int have_callsite = 0;
    if (!text || !out || !expected || expected > CP210_PROFILE_MAX_FP ||
        length > CP210_PROFILE_MAX_TEXT) return 0;
    memset(out, 0, sizeof(*out));
    while (at < length) {
        size_t end = at, n;
        const char *line = text + at;
        while (end < length && text[end] != '\n') ++end;
        n = end - at;
        if (n && line[n - 1] == '\r') --n;
        at = end < length ? end + 1 : end;
        if (!n) continue;
        if (!line_no++) {
            if (n != sizeof(CP210_PROFILE_MAGIC) - 1 || memcmp(line, CP210_PROFILE_MAGIC, n)) return 0;
        } else if (n > 7 && !memcmp(line, "sha256=", 7)) {
            continue;
        } else if (n > 3 && !memcmp(line, "fp=", 3)) {
            if (out->count >= expected ||
                !cp210_profile_addr(line + 3, n - 3, &out->fp[out->count])) return 0;
            ++out->count;
        } else if (n > 17 && !memcmp(line, "callsite_srcvers=", 17)) {
            if (have_callsite || !cp210_profile_addr(line + 17, n - 17, &out->callsite_srcvers)) return 0;
            have_callsite = 1;
        } else {
            return 0;
        }
    }
    return line_no && have_callsite && out->count == expected;
}
#endif
