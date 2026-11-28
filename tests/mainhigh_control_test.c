#define _POSIX_C_SOURCE 200809L
#include "../hook/wireless/mainhigh_control.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static void sleep_ms(unsigned ms)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
    nanosleep(&ts, NULL);
}

/* Deterministic XOR + simple keyed tag fixture for host unit tests (never used in production). */
static uint8_t tag_byte(const uint8_t key[32], const uint8_t nonce[8],
                        const uint8_t *aad, size_t aad_len,
                        const uint8_t *ct, size_t len, unsigned idx)
{
    uint8_t acc = (uint8_t)(key[idx] ^ nonce[idx & 7u] ^ (uint8_t)len);
    for (size_t i = 0; i < aad_len; ++i) acc ^= aad[i];
    for (size_t i = 0; i < len; ++i) acc = (uint8_t)(acc + ct[i] + idx);
    return acc;
}

static void fixture_seal(const uint8_t key[32], const uint8_t nonce[8],
                         const uint8_t *aad, size_t aad_len,
                         const uint8_t *pt, size_t len,
                         uint8_t *ct, uint8_t tag[16])
{
    for (size_t i = 0; i < len; ++i) ct[i] = (uint8_t)(pt[i] ^ key[i & 31u] ^ nonce[i & 7u]);
    for (unsigned i = 0; i < 16; ++i) tag[i] = tag_byte(key, nonce, aad, aad_len, ct, len, i);
}

static int fixture_open(const uint8_t key[32], const uint8_t nonce[8],
                        const void *aad, size_t aad_len,
                        const void *ct, size_t len,
                        const uint8_t tag[16], void *pt)
{
    const uint8_t *c = (const uint8_t *)ct;
    uint8_t *p = (uint8_t *)pt;
    uint8_t diff = 0;
    for (unsigned i = 0; i < 16; ++i) {
        diff |= (uint8_t)(tag[i] ^ tag_byte(key, nonce, (const uint8_t *)aad, aad_len, c, len, i));
    }
    if (diff != 0) return -6754;
    for (size_t i = 0; i < len; ++i) p[i] = (uint8_t)(c[i] ^ key[i & 31u] ^ nonce[i & 7u]);
    return 0;
}

struct delivered_au {
    pthread_mutex_t lock;
    unsigned count;
    uint32_t last_ts;
    size_t last_len;
    uint8_t last_data[256];
};

static int on_deliver(void *jitter, uint32_t ts, const void *au, size_t len)
{
    struct delivered_au *d = (struct delivered_au *)jitter;
    pthread_mutex_lock(&d->lock);
    d->count++;
    d->last_ts = ts;
    d->last_len = len;
    if (len <= sizeof(d->last_data)) memcpy(d->last_data, au, len);
    pthread_mutex_unlock(&d->lock);
    return 0;
}

static int make_peer_udp(uint16_t *port_out)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(fd >= 0);
    struct timeval tv = {1, 0};
    assert(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t len = sizeof(addr);
    assert(getsockname(fd, (struct sockaddr *)&addr, &len) == 0);
    *port_out = ntohs(addr.sin_port);
    return fd;
}

static void test_sync_retx_and_aead_loopback(void)
{
    uint8_t key[32];
    for (unsigned i = 0; i < 32; ++i) key[i] = (uint8_t)(0x40u + i);
    struct delivered_au deliv = { .lock = PTHREAD_MUTEX_INITIALIZER };

    cp_mainhigh_control *ctrl = cp_mainhigh_control_create(1, key, &deliv, fixture_open, on_deliver);
    assert(ctrl != NULL);
    uint16_t ctrl_port = cp_mainhigh_control_port(ctrl);
    assert(ctrl_port > 0);

    uint16_t peer_port = 0;
    int peer_fd = make_peer_udp(&peer_port);

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dst.sin_port = htons(ctrl_port);

    /* 1. Send PT 212 (0xD4) Sync packet from peer to receiver controlPort */
    uint8_t sync_pkt[20] = {
        0x90, 0xD4, 0x00, 0x04,
        0x00, 0x01, 0x00, 0x00,                         /* rtp_minus_latency = 65536 */
        0xE1, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF, /* ntp */
        0x00, 0x01, 0x20, 0x00                          /* rtp_at_ntp = 73728 */
    };
    assert(sendto(peer_fd, sync_pkt, sizeof(sync_pkt), 0, (struct sockaddr *)&dst, sizeof(dst)) == sizeof(sync_pkt));

    struct cp_mh_clock_sync sync;
    struct cp_mh_stats stats;
    for (int i = 0; i < 50; ++i) {
        cp_mainhigh_control_snapshot(ctrl, &sync, &stats);
        if (sync.valid) break;
        sleep_ms(10);
    }
    assert(sync.valid == 1);
    assert(sync.rtp_minus_latency == 0x00010000u);
    assert(sync.ntp_timestamp == UINT64_C(0xE123456789ABCDEF));
    assert(sync.rtp_at_ntp == 0x00012000u);
    assert(sync.sync_packets == 1u);
    assert(stats.sync_rx == 1u);

    /* 2. Simulate RTP sequence 100 -> 103 (missing 101, 102) => PT 213 Retransmit Request! */
    cp_mainhigh_control_on_rtp_seq(ctrl, 100, UINT64_C(1000000000));
    cp_mainhigh_control_on_rtp_seq(ctrl, 103, UINT64_C(1020000000));

    uint8_t req[64];
    ssize_t rn = recv(peer_fd, req, sizeof(req), 0);
    assert(rn == 8);
    assert(req[0] == 0x80 && req[1] == 213 && req[2] == 0 && req[3] == 1);
    assert(((uint16_t)req[4] << 8 | req[5]) == 101u);
    assert(((uint16_t)req[6] << 8 | req[7]) == 2u);

    /* Large discontinuity (>64) must resync cleanly without emitting a flood request */
    cp_mainhigh_control_on_rtp_seq(ctrl, 500, UINT64_C(2000000000));
    cp_mainhigh_control_snapshot(ctrl, NULL, &stats);
    assert(stats.retx_req_tx == 1u);

    /* 3. Peer answers with PT 214 (0xD6) encrypted retransmit response for seq 101 */
    const uint8_t au_plain[16] = "AAC-RETX-FRAME1";
    uint8_t retx_resp[4 + 12 + 16 + 16 + 8];
    memset(retx_resp, 0, sizeof(retx_resp));
    retx_resp[0] = 0x80; retx_resp[1] = 214; retx_resp[2] = 0; retx_resp[3] = 13;
    uint8_t *rtp = retx_resp + 4;
    rtp[0] = 0x80; rtp[1] = 0x60;
    rtp[2] = 0x00; rtp[3] = 101;
    rtp[4] = 0x00; rtp[5] = 0x01; rtp[6] = 0x04; rtp[7] = 0x00; /* ts = 0x10400 */
    rtp[8] = 0x11; rtp[9] = 0x22; rtp[10] = 0x33; rtp[11] = 0x44;
    uint8_t nonce[8] = {1,2,3,4,5,6,7,8};
    fixture_seal(key, nonce, rtp + 4, 8, au_plain, sizeof(au_plain),
                 rtp + 12, rtp + 12 + sizeof(au_plain));
    memcpy(rtp + 12 + sizeof(au_plain) + 16, nonce, 8);

    assert(sendto(peer_fd, retx_resp, sizeof(retx_resp), 0, (struct sockaddr *)&dst, sizeof(dst)) == (ssize_t)sizeof(retx_resp));
    for (int i = 0; i < 50; ++i) {
        pthread_mutex_lock(&deliv.lock);
        unsigned c = deliv.count;
        pthread_mutex_unlock(&deliv.lock);
        if (c == 1) break;
        sleep_ms(10);
    }
    pthread_mutex_lock(&deliv.lock);
    assert(deliv.count == 1);
    assert(deliv.last_ts == 0x00010400u);
    assert(deliv.last_len == sizeof(au_plain));
    assert(memcmp(deliv.last_data, au_plain, sizeof(au_plain)) == 0);
    pthread_mutex_unlock(&deliv.lock);

    /* 4. Tampered tag on PT 214 must be rejected with zero delivery */
    retx_resp[sizeof(retx_resp) - 10] ^= 0xFF;
    assert(sendto(peer_fd, retx_resp, sizeof(retx_resp), 0, (struct sockaddr *)&dst, sizeof(dst)) == (ssize_t)sizeof(retx_resp));
    for (int i = 0; i < 50; ++i) {
        cp_mainhigh_control_snapshot(ctrl, NULL, &stats);
        if (stats.retx_auth_fail == 1u) break;
        sleep_ms(10);
    }
    assert(stats.retx_auth_fail == 1u);
    assert(stats.retx_resp_rx == 1u);
    pthread_mutex_lock(&deliv.lock);
    assert(deliv.count == 1u);
    pthread_mutex_unlock(&deliv.lock);

    close(peer_fd);
    cp_mainhigh_control_destroy(ctrl);
}

static uint64_t test_now_ns(void)
{
    struct timespec ts;
    assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static void test_carplay_peer_learning_retries_and_futile(void)
{
    uint8_t key[32];
    for (unsigned i = 0; i < 32; ++i) key[i] = (uint8_t)(0x70u + i);
    struct delivered_au deliv = { .lock = PTHREAD_MUTEX_INITIALIZER };

    cp_mainhigh_control *ctrl = cp_mainhigh_control_create(3, key, &deliv, fixture_open, on_deliver);
    assert(ctrl != NULL);
    uint16_t ctrl_port = cp_mainhigh_control_port(ctrl);
    assert(ctrl_port > 0);

    uint16_t peer_port = 0;
    int peer_fd = make_peer_udp(&peer_port);

    /* Invalid / zero peer addresses must return 0 (rejected) so callers fall back
     * to getpeername instead of latching peer_learned=1 on an unusable address. */
    struct sockaddr_in bad_src;
    memset(&bad_src, 0, sizeof(bad_src));
    bad_src.sin_family = AF_INET;
    bad_src.sin_addr.s_addr = 0;
    assert(cp_mainhigh_control_set_peer_addr(ctrl, &bad_src, sizeof(bad_src)) == 0);

    /* Unauthenticated pre-RTP PT 212 from a spoofed IP must be overwritten once
     * the authenticated RTP peer IP arrives via cp_mainhigh_control_set_peer_addr. */
    struct sockaddr_in spoof_src;
    memset(&spoof_src, 0, sizeof(spoof_src));
    spoof_src.sin_family = AF_INET;
    spoof_src.sin_addr.s_addr = htonl(0x0A010203u); /* 10.1.2.3 */
    spoof_src.sin_port = htons(44444);
    uint8_t spoof_sync[20] = { 0x80, 212, 0x00, 0x04 };
    assert(cp_mainhigh_control_handle_packet(ctrl, spoof_sync, sizeof(spoof_sync),
                                             &spoof_src, sizeof(spoof_src), 1000u) == 0);

    /* Simulate CarPlay MainHigh: SETUP supplies controlPort and first
     * authenticated RTP packet supplies peer IP (overriding spoofed pre-RTP PT 212). */
    cp_mainhigh_control_set_remote_port(ctrl, peer_port);
    struct sockaddr_in rtp_src;
    memset(&rtp_src, 0, sizeof(rtp_src));
    rtp_src.sin_family = AF_INET;
    rtp_src.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    rtp_src.sin_port = htons(55555); /* RTP data port != controlPort */
    assert(cp_mainhigh_control_set_peer_addr(ctrl, &rtp_src, sizeof(rtp_src)) == 1);

    /* Post-auth spoofed PT 212 and 8-byte PT 214 FUTILE from 10.1.2.3 must be rejected. */
    assert(cp_mainhigh_control_handle_packet(ctrl, spoof_sync, sizeof(spoof_sync),
                                             &spoof_src, sizeof(spoof_src), 2000u) == -1);
    uint8_t spoof_futile[8] = { 0x80, 214, 0x00, 0x01, 0x00, 201, 0x00, 0x00 };
    assert(cp_mainhigh_control_handle_packet(ctrl, spoof_futile, sizeof(spoof_futile),
                                             &spoof_src, sizeof(spoof_src), 3000u) == -1);

    struct cp_mh_clock_sync sync_st;
    struct cp_mh_stats stats;
    cp_mainhigh_control_snapshot(ctrl, &sync_st, &stats);
    assert(sync_st.valid == 0);
    assert(stats.peer_valid == 1);
    assert(stats.remote_port == peer_port);
    assert(stats.malformed_rx == 2u);

    /* Gap 200 -> 203 (missing 201, 202) triggers initial PT 213 to peer_port! */
    uint64_t t0 = test_now_ns();
    cp_mainhigh_control_on_rtp_seq(ctrl, 200, t0);
    cp_mainhigh_control_on_rtp_seq(ctrl, 203, t0 + UINT64_C(1000000));

    uint8_t req[64];
    ssize_t rn = recv(peer_fd, req, sizeof(req), 0);
    assert(rn == 8);
    assert(req[0] == 0x80 && req[1] == 213);
    assert(((uint16_t)req[4] << 8 | req[5]) == 201u);
    assert(((uint16_t)req[6] << 8 | req[7]) == 2u);

    /* Apple RTCPRetransmitResponseFail (8-byte PT 214) for seq 201 clears 201
     * without counting malformed_rx. */
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dst.sin_port = htons(ctrl_port);
    uint8_t futile[8] = { 0x80, 214, 0x00, 0x01, 0x00, 201, 0x00, 0x00 };
    assert(sendto(peer_fd, futile, sizeof(futile), 0, (struct sockaddr *)&dst, sizeof(dst)) == 8);
    for (int i = 0; i < 50; ++i) {
        cp_mainhigh_control_snapshot(ctrl, NULL, &stats);
        if (stats.retx_futile_rx == 1u) break;
        sleep_ms(2);
    }
    assert(stats.retx_futile_rx == 1u);
    assert(stats.malformed_rx == 2u);

    /* Advance beyond CP_MH_RETX_MIN_GAP_NS on an in-order RTP packet (delta == 0):
     * must automatically retry ONLY still-missing seq 202 (NOT futile 201)! */
    cp_mainhigh_control_on_rtp_seq(ctrl, 204, t0 + UINT64_C(1000000) + CP_MH_RETX_MIN_GAP_NS + 1u);
    rn = recv(peer_fd, req, sizeof(req), 0);
    assert(rn == 8);
    assert(req[0] == 0x80 && req[1] == 213);
    assert(((uint16_t)req[4] << 8 | req[5]) == 202u);
    assert(((uint16_t)req[6] << 8 | req[7]) == 1u);

    cp_mainhigh_control_snapshot(ctrl, NULL, &stats);
    assert(stats.retx_retry_tx >= 1u);

    /* Burst loss > CP_MH_RETX_MAX_COUNT (delta = 20: seq 204 -> 225, missing 205..224):
     * immediately requests first 16 [205..220], stages tail [221..224] with retries==0,
     * and emits [221..224] on next in-order packet WITHOUT inflating retx_retry_tx. */
    uint32_t retries_before = stats.retx_retry_tx;
    uint64_t t_burst = test_now_ns();
    cp_mainhigh_control_on_rtp_seq(ctrl, 225, t_burst);
    rn = recv(peer_fd, req, sizeof(req), 0);
    assert(rn == 8 && req[0] == 0x80 && req[1] == 213);
    assert(((uint16_t)req[4] << 8 | req[5]) == 205u);
    assert(((uint16_t)req[6] << 8 | req[7]) == 16u);
    /* Clear earlier seq 202 so only staged tail [221..224] is immediately due. */
    uint8_t futile202[8] = { 0x80, 214, 0x00, 0x01, 0x00, 202, 0x00, 0x00 };
    assert(sendto(peer_fd, futile202, sizeof(futile202), 0, (struct sockaddr *)&dst, sizeof(dst)) == 8);
    for (int i = 0; i < 50; ++i) {
        cp_mainhigh_control_snapshot(ctrl, NULL, &stats);
        if (stats.retx_futile_rx == 2u) break;
        sleep_ms(2);
    }
    assert(stats.retx_futile_rx == 2u);
    /* Next in-order packet 1ms later (< 40ms retry gap) sends staged tail [221..224]. */
    cp_mainhigh_control_on_rtp_seq(ctrl, 226, t_burst + UINT64_C(1000000));
    rn = recv(peer_fd, req, sizeof(req), 0);
    assert(rn == 8 && req[0] == 0x80 && req[1] == 213);
    assert(((uint16_t)req[4] << 8 | req[5]) == 221u);
    assert(((uint16_t)req[6] << 8 | req[7]) == 4u);
    cp_mainhigh_control_snapshot(ctrl, NULL, &stats);
    assert(stats.retx_retry_tx == retries_before);

    close(peer_fd);
    cp_mainhigh_control_destroy(ctrl);
}

static void test_fuzz_10000_mutations(void)
{
    uint8_t key[32] = {0};
    struct delivered_au deliv = { .lock = PTHREAD_MUTEX_INITIALIZER };
    cp_mainhigh_control *ctrl = cp_mainhigh_control_create(2, key, &deliv, fixture_open, on_deliver);
    assert(ctrl != NULL);

    uint32_t rng = 0xC0FFEE42u;
    uint8_t buf[2200];
    for (unsigned i = 0; i < 10000; ++i) {
        rng = rng * 1664525u + 1013904223u;
        size_t len = rng % sizeof(buf);
        for (size_t j = 0; j < len; ++j) {
            rng = rng * 1664525u + 1013904223u;
            buf[j] = (uint8_t)(rng >> 24);
        }
        /* Bias some packets to valid RTCP version / PT 212 / 214 */
        if (len >= 2 && (i & 3u) == 0) {
            buf[0] = 0x80;
            buf[1] = (i & 4u) ? 212 : 214;
        }
        (void)cp_mainhigh_control_handle_packet(ctrl, buf, len, NULL, 0, (uint64_t)i * 1000000u);
    }

    cp_mainhigh_control_destroy(ctrl);
}

int main(void)
{
    test_sync_retx_and_aead_loopback();
    test_carplay_peer_learning_retries_and_futile();
    test_fuzz_10000_mutations();
    puts("MainHigh 102 control engine: PT 212 sync, CarPlay RTP peer+retries+futile, PT 213/214 AEAD + 10000 fuzz PASS");
    return 0;
}
