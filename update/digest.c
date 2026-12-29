/* The QNX 6.5 SDP already supplies libcrypto and these streaming primitives. */
#define OPENSSL_API_COMPAT 0x10100000L
#include "digest.h"
#include <errno.h>
#include <openssl/sha.h>
#include <stdlib.h>
#include <unistd.h>

static void finish(SHA256_CTX *ctx, char out[65])
{
    unsigned char hash[SHA256_DIGEST_LENGTH];
    static const char digits[] = "0123456789abcdef";
    size_t i;
    if (SHA256_Final(hash, ctx) != 1) abort();
    for (i = 0; i < sizeof(hash); ++i) {
        out[i * 2] = digits[hash[i] >> 4];
        out[i * 2 + 1] = digits[hash[i] & 15];
    }
    out[64] = 0;
}

void digest_bytes(const void *p, size_t n, char out[65])
{
    SHA256_CTX ctx;
    if (SHA256_Init(&ctx) != 1 || SHA256_Update(&ctx, p, n) != 1) abort();
    finish(&ctx, out);
}

int digest_fd(int fd, off_t offset, size_t n, char out[65])
{
    SHA256_CTX ctx;
    unsigned char block[8192];
    if (offset < 0 || SHA256_Init(&ctx) != 1) return -1;
    while (n) {
        ssize_t got = pread(fd, block, n < sizeof(block) ? n : sizeof(block), offset);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0 || SHA256_Update(&ctx, block, (size_t)got) != 1) return -1;
        offset += got;
        n -= (size_t)got;
    }
    finish(&ctx, out);
    return 0;
}
