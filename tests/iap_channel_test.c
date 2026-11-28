#include "../hook/wireless/iap_channel.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Deterministic XOR-MAC test cipher matching [2B LE len][cipher][16B tag] contract. */
static void test_seal(const uint8_t key[32], const uint8_t nonce[8],
                      const uint8_t *aad, size_t aad_len,
                      const uint8_t *plain, size_t len,
                      uint8_t *cipher, uint8_t tag[16])
{
    uint8_t acc = 0xA5u;
    for (size_t i = 0; i < aad_len; ++i) acc ^= aad[i];
    for (size_t i = 0; i < 8; ++i) acc ^= nonce[i];
    for (size_t i = 0; i < len; ++i) {
        uint8_t mask = (uint8_t)(key[i % 32] ^ nonce[i % 8] ^ (uint8_t)i);
        cipher[i] = plain[i] ^ mask;
        acc = (uint8_t)((acc * 33u) ^ plain[i]);
    }
    memset(tag, acc, 16);
}

static int test_open(const uint8_t key[32], const uint8_t nonce[8],
                     const void *aad, size_t aad_len,
                     const void *cipher, size_t len,
                     const uint8_t tag[16], void *plain)
{
    const uint8_t *a = (const uint8_t *)aad;
    const uint8_t *c = (const uint8_t *)cipher;
    uint8_t *p = (uint8_t *)plain;
    uint8_t acc = 0xA5u;
    for (size_t i = 0; i < aad_len; ++i) acc ^= a[i];
    for (size_t i = 0; i < 8; ++i) acc ^= nonce[i];
    for (size_t i = 0; i < len; ++i) {
        uint8_t mask = (uint8_t)(key[i % 32] ^ nonce[i % 8] ^ (uint8_t)i);
        p[i] = c[i] ^ mask;
        acc = (uint8_t)((acc * 33u) ^ p[i]);
    }
    for (size_t i = 0; i < 16; ++i) {
        if (tag[i] != acc) return -1;
    }
    return 0;
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void put_le64(uint8_t out[8], uint64_t v)
{
    for (unsigned i = 0; i < 8; ++i) out[i] = (uint8_t)(v >> (8u * i));
}

struct sink {
    uint8_t data[4096];
    size_t len;
    unsigned calls;
};

static int deliver_cb(const uint8_t *bytes, size_t len, void *vctx)
{
    struct sink *s = (struct sink *)vctx;
    assert(s->len + len <= sizeof(s->data));
    memcpy(s->data + s->len, bytes, len);
    s->len += len;
    s->calls++;
    return 0;
}

static size_t build_pkg(uint8_t *out, uint32_t msg_type, const uint8_t *body, size_t body_len)
{
    uint32_t total = (uint32_t)(CP_IAP_PKG_HEADER + body_len);
    memset(out, 0, CP_IAP_PKG_HEADER);
    put_be32(out, total);
    put_be32(out + 16, msg_type);
    if (body_len) memcpy(out + CP_IAP_PKG_HEADER, body, body_len);
    return total;
}

static size_t wrap_frame(uint8_t *out, const uint8_t key[32], uint64_t ctr,
                         const uint8_t *plain, size_t len)
{
    uint8_t nonce[8];
    put_le64(nonce, ctr);
    out[0] = (uint8_t)(len & 0xffu);
    out[1] = (uint8_t)((len >> 8) & 0xffu);
    test_seal(key, nonce, out, 2, plain, len, out + 2, out + 2 + len);
    return 2u + len + 16u;
}

int main(void)
{
    uint8_t key[32];
    for (unsigned i = 0; i < 32; ++i) key[i] = (uint8_t)(0x10u + i);

    struct cp_iap_parser p;
    cp_iap_parser_init(&p, key, test_open);

    /* Build 3 APTransportPackages: 'comm' (marker), 'sync' (ignored), 'comm' (SYN). */
    const uint8_t iap_marker[6] = { 0xff, 0x55, 0x02, 0x00, 0xee, 0x10 };
    const uint8_t iap_syn[9] = { 0xff, 0x5a, 0x00, 0x09, 0x80, 0x01, 0x00, 0x00, 0x10 };
    const uint8_t ignored_body[4] = { 1, 2, 3, 4 };

    uint8_t plain[512];
    size_t poff = 0;
    poff += build_pkg(plain + poff, CP_IAP_MSG_TYPE_COMM, iap_marker, sizeof(iap_marker));
    poff += build_pkg(plain + poff, 0x73796e63u /* 'sync' */, ignored_body, sizeof(ignored_body));
    poff += build_pkg(plain + poff, CP_IAP_MSG_TYPE_COMM, iap_syn, sizeof(iap_syn));

    /* Split plaintext across TWO encrypted frames right in the middle of package #2. */
    uint8_t wire[1024];
    size_t split = 40;
    size_t w1 = wrap_frame(wire, key, 0, plain, split);
    size_t w2 = wrap_frame(wire + w1, key, 1, plain + split, poff - split);
    size_t wtotal = w1 + w2;

    /* Feed byte-by-byte to exercise every partial-read boundary. */
    struct sink s;
    memset(&s, 0, sizeof(s));
    for (size_t i = 0; i < wtotal; ++i) {
        assert(cp_iap_parser_feed(&p, wire + i, 1, deliver_cb, &s) == 0);
    }
    assert(s.calls == 2);
    assert(s.len == sizeof(iap_marker) + sizeof(iap_syn));
    assert(memcmp(s.data, iap_marker, sizeof(iap_marker)) == 0);
    assert(memcmp(s.data + sizeof(iap_marker), iap_syn, sizeof(iap_syn)) == 0);

    /* Tampered auth tag must fail cleanly. */
    uint8_t bad[128];
    size_t bw = wrap_frame(bad, key, 2, plain, 32);
    bad[bw - 1] ^= 0x01u;
    assert(cp_iap_parser_feed(&p, bad, bw, deliver_cb, &s) == -1);

    cp_iap_parser_free(&p);

    /* Initial 0-length encrypted frame when plain_buf is still NULL must not UB. */
    cp_iap_parser_init(&p, key, test_open);
    memset(&s, 0, sizeof(s));
    uint8_t zero_wire[32];
    uint8_t empty_plain[1] = { 0 };
    size_t zw = wrap_frame(zero_wire, key, 0, empty_plain, 0);
    assert(cp_iap_parser_feed(&p, zero_wire, zw, deliver_cb, &s) == 0);
    assert(s.calls == 0);
    cp_iap_parser_free(&p);

    /* Implausible APTransportPackage size (<32) must fail cleanly. */
    cp_iap_parser_init(&p, key, test_open);
    uint8_t tiny_pkg[32];
    memset(tiny_pkg, 0, sizeof(tiny_pkg));
    put_be32(tiny_pkg, 12u);
    size_t tw = wrap_frame(bad, key, 0, tiny_pkg, sizeof(tiny_pkg));
    assert(cp_iap_parser_feed(&p, bad, tw, deliver_cb, &s) == -1);
    cp_iap_parser_free(&p);

    puts("iap_channel parser test: PASS");
    return 0;
}
