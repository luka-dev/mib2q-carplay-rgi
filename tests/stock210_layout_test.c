/* Runs the hook's real receiver check (hook/wireless/stock210_abi.c) against a
 * stock libairplay.so image and the profile the installer wrote for it.
 * Built -m32: the check refuses any other pointer size, as on the unit.
 *
 *   stock210_layout_test LIBAIRPLAY PROFILE|- CREATE REQUEST EXPECT [CALLSITE]
 *
 * CREATE and REQUEST are the image-relative addresses the hook would be handed;
 * EXPECT is 1 when the receiver must be accepted. */
#define _GNU_SOURCE
#include <assert.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *profile_path;
static uint8_t *image;
static int fake_dladdr(const void *address, Dl_info *info)
{
    (void)address;
    memset(info, 0, sizeof(*info));
    info->dli_fbase = image;
    return 1;
}
#define CP210_PROFILE_PATH profile_path
#define dladdr fake_dladdr
#include "../hook/wireless/stock210_abi.c"
#undef dladdr

void log_write(log_level_t level, const char *module, const char *fmt, ...)
{
    (void)level;(void)module;(void)fmt;
}

int cp_pair_read(cp_pair_connection *connection, void *buffer, size_t capacity, size_t *length)
{
    (void)connection;(void)buffer;(void)capacity;(void)length;
    return -1;
}

int main(int argc, char **argv)
{
    FILE *file;
    long size;
    uint32_t create, request, callsite;
    int expect;
    assert(argc == 6 || argc == 7);
    file = fopen(argv[1], "rb");
    assert(file && !fseek(file, 0, SEEK_END));
    size = ftell(file);
    assert(size > 0x1000 && !fseek(file, 0, SEEK_SET));
    image = malloc((size_t)size);
    assert(image && fread(image, 1, (size_t)size, file) == (size_t)size);
    fclose(file);
    profile_path = strcmp(argv[2], "-") ? argv[2] : "/nonexistent/airplay210.profile";
    create = (uint32_t)strtoul(argv[3], NULL, 16);
    request = (uint32_t)strtoul(argv[4], NULL, 16);
    expect = atoi(argv[5]);

    assert(!cp210_callsite(image + 0x211cc, CP210_REF_CALLSITE_SRCVERS));
    assert(cp210_matches(image + create, image + request) == expect);
    if (expect) {
        assert(argc == 7);
        callsite = (uint32_t)strtoul(argv[6], NULL, 16);
        assert(cp210_callsite(image + callsite, CP210_REF_CALLSITE_SRCVERS));
        assert(!cp210_callsite(image + callsite + 4, CP210_REF_CALLSITE_SRCVERS));
        assert(!cp210_callsite(image + callsite, 0x1234));
        /* A call site that only exists in another layout must not match. */
        if (callsite != CP210_REF_CALLSITE_SRCVERS)
            assert(!cp210_callsite(image + CP210_REF_CALLSITE_SRCVERS, CP210_REF_CALLSITE_SRCVERS));
    } else {
        assert(!cp210_callsite(image + 0x211cc, CP210_REF_CALLSITE_SRCVERS));
    }
    free(image);
    return 0;
}
