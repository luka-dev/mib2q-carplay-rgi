/* The installer's AirPlay 210 address profile: the hook-side parser must
 * accept exactly what deploy/binpatch/wireless_install.py writes and reject
 * everything else, because a wrong address would be compared in the receiver. */
#include <stdint.h>
#include "wireless/stock210_fingerprint.h"
#include "wireless/stock210_profile.h"
#include <assert.h>
#include <stdio.h>

#define COUNT (sizeof(cp210_fingerprints) / sizeof(cp210_fingerprints[0]))

static int parse(const char *text, struct cp210_profile *out)
{
    return cp210_profile_parse(text, strlen(text), COUNT, out);
}

static size_t build(char *text, size_t size, size_t entries, const char *callsite)
{
    size_t used = (size_t)snprintf(text, size, "%s\nsha256=%064d\n", CP210_PROFILE_MAGIC, 0), i;
    for (i = 0; i < entries; ++i)
        used += (size_t)snprintf(text + used, size - used, "fp=0x%lx\n",
                                 (unsigned long)cp210_fingerprints[i % COUNT].address);
    if (callsite) used += (size_t)snprintf(text + used, size - used, "callsite_srcvers=%s\n", callsite);
    assert(used < size);
    return used;
}

int main(int argc, char **argv)
{
    struct cp210_profile profile;
    char text[CP210_PROFILE_MAX_TEXT * 2];
    size_t i;

    assert(COUNT == 23 && COUNT <= CP210_PROFILE_MAX_FP);

    /* The reference layout round-trips. */
    build(text, sizeof(text), COUNT, "0x211cc");
    assert(parse(text, &profile));
    assert(profile.count == COUNT && profile.callsite_srcvers == CP210_REF_CALLSITE_SRCVERS);
    for (i = 0; i < COUNT; ++i) assert(profile.fp[i] == cp210_fingerprints[i].address);

    /* Wrong entry counts, a missing or repeated call site. */
    build(text, sizeof(text), COUNT - 1, "0x211cc");
    assert(!parse(text, &profile));
    build(text, sizeof(text), COUNT + 1, "0x211cc");
    assert(!parse(text, &profile));
    build(text, sizeof(text), COUNT, NULL);
    assert(!parse(text, &profile));
    i = build(text, sizeof(text), COUNT, "0x211cc");
    snprintf(text + i, sizeof(text) - i, "callsite_srcvers=0x211cc\n");
    assert(!parse(text, &profile));

    /* Malformed addresses: unaligned, zero, out of range, no prefix, junk, too long. */
    {
        static const char *const bad[] = {"0x211cd", "0x0", "0x200000", "211cc", "0x211cg",
                                          "0x", "0x00000000211cc", " 0x211cc", "-0x211cc"};
        for (i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
            build(text, sizeof(text), COUNT, bad[i]);
            assert(!parse(text, &profile));
        }
    }

    /* Wrong header, unknown key, empty input, oversized input. */
    build(text, sizeof(text), COUNT, "0x211cc");
    text[0] = 'A';
    assert(!parse(text, &profile));
    i = build(text, sizeof(text), COUNT, "0x211cc");
    snprintf(text + i, sizeof(text) - i, "base=0x1000\n");
    assert(!parse(text, &profile));
    assert(!parse("", &profile));
    assert(!cp210_profile_parse(text, CP210_PROFILE_MAX_TEXT + 1, COUNT, &profile));
    assert(!cp210_profile_parse(NULL, 0, COUNT, &profile));

    /* CRLF and a missing final newline are tolerated. */
    build(text, sizeof(text), COUNT, "0x211cc");
    text[strlen(text) - 1] = 0;
    assert(parse(text, &profile));
    snprintf(text, sizeof(text), "%s\r\n", CP210_PROFILE_MAGIC);
    for (i = 0; i < COUNT; ++i)
        snprintf(text + strlen(text), sizeof(text) - strlen(text), "fp=0x%lx\r\n",
                 (unsigned long)cp210_fingerprints[i].address);
    snprintf(text + strlen(text), sizeof(text) - strlen(text), "callsite_srcvers=0x211cc\r\n");
    assert(parse(text, &profile));

    /* A profile written by the installer for the CN K1004 receiver. */
    if (argc > 1) {
        FILE *file = fopen(argv[1], "rb");
        size_t got;
        assert(file);
        got = fread(text, 1, sizeof(text), file);
        fclose(file);
        assert(cp210_profile_parse(text, got, COUNT, &profile));
        assert(profile.fp[0] == 0x6bd4c && profile.fp[1] == 0x30280);
        assert(profile.fp[COUNT - 1] == 0x20c2c && profile.callsite_srcvers == 0x210d4);
    }
    puts("OK");
    return 0;
}
