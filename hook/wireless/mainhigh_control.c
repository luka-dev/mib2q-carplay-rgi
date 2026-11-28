#define _POSIX_C_SOURCE 200809L
#include "mainhigh_control.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define RTCP_PT_SYNC       212u /* 0xD4 */
#define RTCP_PT_RETX_REQ   213u /* 0xD5 */
#define RTCP_PT_RETX_RESP  214u /* 0xD6 */
#define MH_PACKET_MAX      2048u

struct retx_slot {
    int used;
    uint16_t seq;
    uint8_t retries;
    uint64_t last_sent_ns;
};

struct cp_mainhigh_control {
    int fd;
    uint16_t port;
    uint64_t generation;
    uint8_t read_key[32];
    void *jitter;
    cp_mh_open_fn open_fn;
    cp_mh_deliver_fn deliver_fn;

    pthread_t thread;
    int thread_started;
    pthread_mutex_t lock;
    int stop_flag;

    struct sockaddr_storage peer_addr;
    socklen_t peer_len;
    uint16_t remote_port;
    int peer_valid;
    int peer_from_rtcp;

    struct cp_mh_clock_sync clock_sync;
    struct cp_mh_stats stats;

    int seq_initialized;
    uint16_t expected_seq;
    struct retx_slot retx[CP_MH_RETX_SLOTS];
};

static void mh_erase(void *p, size_t n)
{
    volatile uint8_t *b = (volatile uint8_t *)p;
    while (n--) *b++ = 0;
}

static uint64_t mh_now_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static uint64_t be64(const uint8_t *p)
{
    return ((uint64_t)be32(p) << 32) | (uint64_t)be32(p + 4);
}

static void clear_retx_seq_locked(struct cp_mainhigh_control *c, uint16_t seq)
{
    for (unsigned i = 0; i < CP_MH_RETX_SLOTS; ++i) {
        if (c->retx[i].used && c->retx[i].seq == seq) {
            c->retx[i].used = 0;
        }
    }
}

static void prune_old_retx_locked(struct cp_mainhigh_control *c, uint16_t head)
{
    for (unsigned i = 0; i < CP_MH_RETX_SLOTS; ++i) {
        if (!c->retx[i].used) continue;
        uint16_t age = (uint16_t)(head - c->retx[i].seq);
        if (age > CP_MH_MAX_JUMP || c->retx[i].retries >= CP_MH_RETX_MAX_RETRIES) {
            c->retx[i].used = 0;
        }
    }
}

static int track_retx_seq_locked(struct cp_mainhigh_control *c, uint16_t seq,
                                 uint64_t now_ns, int sent_now)
{
    int free_idx = -1;
    unsigned oldest_idx = 0;
    uint16_t oldest_age = 0;
    for (unsigned i = 0; i < CP_MH_RETX_SLOTS; ++i) {
        if (c->retx[i].used && c->retx[i].seq == seq) {
            if (!sent_now) return 0;
            if (c->retx[i].retries >= CP_MH_RETX_MAX_RETRIES) return 0;
            if (c->retx[i].retries > 0 &&
                now_ns < c->retx[i].last_sent_ns + CP_MH_RETX_MIN_GAP_NS) return 0;
            c->retx[i].retries++;
            c->retx[i].last_sent_ns = now_ns;
            return 1;
        }
        if (!c->retx[i].used && free_idx < 0) {
            free_idx = (int)i;
        } else if (c->retx[i].used) {
            uint16_t age = (uint16_t)(c->expected_seq - c->retx[i].seq);
            if (age >= oldest_age) {
                oldest_age = age;
                oldest_idx = i;
            }
        }
    }
    unsigned idx = free_idx >= 0 ? (unsigned)free_idx : oldest_idx;
    c->retx[idx].used = 1;
    c->retx[idx].seq = seq;
    c->retx[idx].retries = sent_now ? 1u : 0u;
    c->retx[idx].last_sent_ns = sent_now ? now_ns : 0u;
    return 1;
}

static int extract_ipv4(const void *addr, size_t addr_len, struct in_addr *out)
{
    if (!addr || addr_len < sizeof(struct sockaddr)) return 0;
    const struct sockaddr *sa = (const struct sockaddr *)addr;
    if (sa->sa_family == AF_INET && addr_len >= sizeof(struct sockaddr_in)) {
        const struct sockaddr_in *in4 = (const struct sockaddr_in *)addr;
        if (in4->sin_addr.s_addr == 0) return 0;
        *out = in4->sin_addr;
        return 1;
    }
    if (sa->sa_family == AF_INET6 && addr_len >= sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)addr;
        static const uint8_t v4mapped[12] = {0,0,0,0,0,0,0,0,0,0,0xff,0xff};
        if (memcmp(in6->sin6_addr.s6_addr, v4mapped, sizeof(v4mapped)) != 0) return 0;
        memcpy(out, in6->sin6_addr.s6_addr + 12, 4);
        return out->s_addr != 0;
    }
    return 0;
}

static int peer_matches_locked(const struct cp_mainhigh_control *c,
                               const void *peer_addr, size_t peer_len)
{
    if (!c->peer_valid || !peer_addr || peer_len == 0) return 1;
    struct in_addr known, incoming;
    if (!extract_ipv4(&c->peer_addr, (size_t)c->peer_len, &known)) return 1;
    if (!extract_ipv4(peer_addr, peer_len, &incoming)) return 0;
    return known.s_addr == incoming.s_addr;
}

int cp_mainhigh_control_handle_packet(cp_mainhigh_control *c,
                                      const uint8_t *packet, size_t length,
                                      const void *peer_addr, size_t peer_len,
                                      uint64_t now_ns)
{
    if (!c || !packet || length < 4u || length > MH_PACKET_MAX) {
        if (c) {
            pthread_mutex_lock(&c->lock);
            c->stats.malformed_rx++;
            pthread_mutex_unlock(&c->lock);
        }
        return -1;
    }
    /* RTCP version must be 2 (top two bits = 10b). */
    if ((packet[0] >> 6) != 2u) {
        pthread_mutex_lock(&c->lock);
        c->stats.malformed_rx++;
        pthread_mutex_unlock(&c->lock);
        return -1;
    }

    uint8_t pt = packet[1];
    if (pt == RTCP_PT_SYNC) {
        if (length < 20u) {
            pthread_mutex_lock(&c->lock);
            c->stats.malformed_rx++;
            pthread_mutex_unlock(&c->lock);
            return -1;
        }
        uint32_t rtp_minus_lat = be32(packet + 4);
        uint64_t ntp = be64(packet + 8);
        uint32_t rtp_at_ntp = be32(packet + 16);

        pthread_mutex_lock(&c->lock);
        if (!peer_matches_locked(c, peer_addr, peer_len)) {
            c->stats.malformed_rx++;
            pthread_mutex_unlock(&c->lock);
            return -1;
        }
        c->clock_sync.rtp_minus_latency = rtp_minus_lat;
        c->clock_sync.ntp_timestamp = ntp;
        c->clock_sync.rtp_at_ntp = rtp_at_ntp;
        c->clock_sync.local_monotonic_ns = now_ns;
        c->clock_sync.sync_packets++;
        c->clock_sync.valid = 1;
        c->stats.sync_rx++;
        if (peer_addr && peer_len > 0 && peer_len <= sizeof(c->peer_addr)) {
            memcpy(&c->peer_addr, peer_addr, peer_len);
            c->peer_len = (socklen_t)peer_len;
            c->peer_valid = 1;
            c->peer_from_rtcp = 1;
        }
        pthread_mutex_unlock(&c->lock);
        return 0;
    }

    if (pt == RTCP_PT_RETX_RESP) {
        /* Apple AirPlay RTCPRetransmitResponseFail: 4-byte RTCP header +
         * 2-byte unrecoverable seq + 2-byte zero pad -> abort retries at once. */
        if (length == 8u) {
            uint16_t fail_seq = be16(packet + 4);
            pthread_mutex_lock(&c->lock);
            if (!peer_matches_locked(c, peer_addr, peer_len)) {
                c->stats.malformed_rx++;
                pthread_mutex_unlock(&c->lock);
                return -1;
            }
            clear_retx_seq_locked(c, fail_seq);
            c->stats.retx_futile_rx++;
            pthread_mutex_unlock(&c->lock);
            return 0;
        }
        /* 4-byte RTCP header + 12-byte RTP header + >=1 byte AU + 16-byte tag + 8-byte nonce */
        if (length <= 4u + 36u) {
            pthread_mutex_lock(&c->lock);
            c->stats.malformed_rx++;
            pthread_mutex_unlock(&c->lock);
            return -1;
        }
        const uint8_t *rtp = packet + 4;
        size_t rtp_len = length - 4u;
        if (rtp[0] != 0x80u) {
            pthread_mutex_lock(&c->lock);
            c->stats.malformed_rx++;
            pthread_mutex_unlock(&c->lock);
            return -1;
        }
        uint16_t seq = be16(rtp + 2);
        uint32_t ts = be32(rtp + 4);
        size_t au_len = rtp_len - 36u;
        uint8_t plain[MH_PACKET_MAX];
        uint8_t key_copy[32];
        void *jitter = NULL;
        cp_mh_open_fn open_fn = NULL;
        cp_mh_deliver_fn deliver_fn = NULL;

        pthread_mutex_lock(&c->lock);
        if (c->stop_flag) {
            pthread_mutex_unlock(&c->lock);
            return -1;
        }
        memcpy(key_copy, c->read_key, sizeof(key_copy));
        jitter = c->jitter;
        open_fn = c->open_fn;
        deliver_fn = c->deliver_fn;
        pthread_mutex_unlock(&c->lock);

        if (!open_fn || !deliver_fn) {
            mh_erase(key_copy, sizeof(key_copy));
            return -1;
        }
        int err = open_fn(key_copy, rtp + rtp_len - 8u, rtp + 4u, 8u,
                          rtp + 12u, au_len, rtp + rtp_len - 24u, plain);
        mh_erase(key_copy, sizeof(key_copy));
        if (err != 0) {
            mh_erase(plain, au_len);
            pthread_mutex_lock(&c->lock);
            c->stats.retx_auth_fail++;
            pthread_mutex_unlock(&c->lock);
            return -1;
        }

        /* Deliver AU without holding ctrl lock (audio_queue has its own rx_lock). */
        int derr = deliver_fn(jitter, ts, plain, au_len);
        mh_erase(plain, au_len);

        pthread_mutex_lock(&c->lock);
        clear_retx_seq_locked(c, seq);
        c->stats.retx_resp_rx++;
        pthread_mutex_unlock(&c->lock);
        return derr;
    }

    pthread_mutex_lock(&c->lock);
    c->stats.malformed_rx++;
    pthread_mutex_unlock(&c->lock);
    return -1;
}

static void send_retx_req_pkt(int fd, const struct sockaddr_storage *peer,
                              socklen_t peer_len, uint16_t first, uint16_t count)
{
    uint8_t pkt[8];
    pkt[0] = 0x80u;
    pkt[1] = RTCP_PT_RETX_REQ;
    pkt[2] = 0x00u;
    pkt[3] = 0x01u;
    pkt[4] = (uint8_t)(first >> 8);
    pkt[5] = (uint8_t)(first & 0xFFu);
    pkt[6] = (uint8_t)(count >> 8);
    pkt[7] = (uint8_t)(count & 0xFFu);
    (void)sendto(fd, pkt, sizeof(pkt), MSG_DONTWAIT,
                 (const struct sockaddr *)peer, peer_len);
}

static int mh_is_stopped(const struct cp_mainhigh_control *c)
{
    return __atomic_load_n(&c->stop_flag, __ATOMIC_ACQUIRE) != 0;
}

static void *control_worker(void *arg)
{
    struct cp_mainhigh_control *c = (struct cp_mainhigh_control *)arg;
    uint8_t buf[MH_PACKET_MAX];
#ifdef __QNX__
    {
        struct sched_param sp;
        memset(&sp, 0, sizeof(sp));
        sp.sched_priority = 18;
        (void)pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
    }
#endif
    while (!mh_is_stopped(c)) {
        struct sockaddr_storage from;
        socklen_t from_len = sizeof(from);
        ssize_t n = recvfrom(c->fd, buf, sizeof(buf), 0,
                             (struct sockaddr *)&from, &from_len);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                cp_mainhigh_control_poll_retries(c, mh_now_ns());
                continue;
            }
            if (errno == EINTR) continue;
            break;
        }
        if (mh_is_stopped(c)) break;
        (void)cp_mainhigh_control_handle_packet(c, buf, (size_t)n,
                                                &from, (size_t)from_len,
                                                mh_now_ns());
    }
    mh_erase(buf, sizeof(buf));
    return NULL;
}

cp_mainhigh_control *cp_mainhigh_control_create(
    uint64_t stream_generation,
    const uint8_t read_key[32],
    void *jitter,
    cp_mh_open_fn open_fn,
    cp_mh_deliver_fn deliver_fn)
{
    if (!read_key || !open_fn || !deliver_fn) return NULL;
    struct cp_mainhigh_control *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->fd = -1;
    c->remote_port = CP_MH_DEFAULT_REMOTE_PORT;
    c->generation = stream_generation;
    memcpy(c->read_key, read_key, sizeof(c->read_key));
    c->jitter = jitter;
    c->open_fn = open_fn;
    c->deliver_fn = deliver_fn;
    if (pthread_mutex_init(&c->lock, NULL) != 0) {
        mh_erase(c, sizeof(*c));
        free(c);
        return NULL;
    }

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) goto fail;
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    int rcvbuf = 262144;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
#ifdef IP_TOS
    {
        int tos = 0xB8; /* DSCP EF / WMM AC_VO so RTCP outranks video traffic */
        (void)setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
    }
#endif
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 30000; /* 30ms recv poll for bounded retransmit retries & clean join */
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) {
        close(fd);
        goto fail;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    /* Prefer ports 6002/6003 (already open in MHI2Q pf.conf UDP 6000:6003)
     * before falling back to an ephemeral port, so pf never drops incoming
     * RTCP_PT_SYNC or RTCP_PT_RETX_RESP packets on uap0. */
    static const uint16_t preferred_ports[] = { 6002, 6003, 0 };
    int bound = 0;
    for (unsigned p = 0; p < sizeof(preferred_ports) / sizeof(preferred_ports[0]); ++p) {
        addr.sin_port = htons(preferred_ports[p]);
        if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            bound = 1;
            break;
        }
    }
    if (!bound) {
        close(fd);
        goto fail;
    }
    socklen_t alen = sizeof(addr);
    if (getsockname(fd, (struct sockaddr *)&addr, &alen) != 0 || addr.sin_port == 0) {
        close(fd);
        goto fail;
    }
    c->fd = fd;
    c->port = ntohs(addr.sin_port);

    if (pthread_create(&c->thread, NULL, control_worker, c) != 0) {
        close(c->fd);
        c->fd = -1;
        goto fail;
    }
    c->thread_started = 1;
    return c;

fail:
    pthread_mutex_destroy(&c->lock);
    mh_erase(c, sizeof(*c));
    free(c);
    return NULL;
}

void cp_mainhigh_control_destroy(cp_mainhigh_control *c)
{
    if (!c) return;
    pthread_mutex_lock(&c->lock);
    __atomic_store_n(&c->stop_flag, 1, __ATOMIC_RELEASE);
    int fd = c->fd;
    pthread_mutex_unlock(&c->lock);

    if (fd >= 0) {
        (void)shutdown(fd, SHUT_RDWR);
    }
    if (c->thread_started) {
        (void)pthread_join(c->thread, NULL);
        c->thread_started = 0;
    }
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
    pthread_mutex_destroy(&c->lock);
    mh_erase(c, sizeof(*c));
    free(c);
}

uint16_t cp_mainhigh_control_port(const cp_mainhigh_control *c)
{
    return c ? c->port : 0;
}

void cp_mainhigh_control_set_remote_port(cp_mainhigh_control *c, uint16_t port)
{
    if (!c) return;
    uint16_t eff = port ? port : CP_MH_DEFAULT_REMOTE_PORT;
    pthread_mutex_lock(&c->lock);
    c->remote_port = eff;
    if (c->peer_valid && !c->peer_from_rtcp && c->peer_addr.ss_family == AF_INET) {
        struct sockaddr_in *sin = (struct sockaddr_in *)&c->peer_addr;
        sin->sin_port = htons(eff);
    }
    pthread_mutex_unlock(&c->lock);
}

int cp_mainhigh_control_set_peer_addr(cp_mainhigh_control *c,
                                      const void *addr, size_t addr_len)
{
    if (!c || !addr || addr_len < sizeof(struct sockaddr)) return 0;
    const struct sockaddr *sa = (const struct sockaddr *)addr;
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    if (sa->sa_family == AF_INET && addr_len >= sizeof(struct sockaddr_in)) {
        const struct sockaddr_in *in4 = (const struct sockaddr_in *)addr;
        if (in4->sin_addr.s_addr == 0) return 0;
        sin.sin_family = AF_INET;
        sin.sin_addr = in4->sin_addr;
    } else if (sa->sa_family == AF_INET6 && addr_len >= sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)addr;
        static const uint8_t v4mapped[12] = {0,0,0,0,0,0,0,0,0,0,0xff,0xff};
        if (memcmp(in6->sin6_addr.s6_addr, v4mapped, sizeof(v4mapped)) != 0) return 0;
        sin.sin_family = AF_INET;
        memcpy(&sin.sin_addr, in6->sin6_addr.s6_addr + 12, 4);
        if (sin.sin_addr.s_addr == 0) return 0;
    } else {
        return 0;
    }

    pthread_mutex_lock(&c->lock);
    /* Only preserve an RTCP-learned port if it came from the SAME IPv4 as this
     * AEAD-authenticated RTP peer. Otherwise overwrite any pre-RTP spoofed PT 212
     * peer address and clear its unauthenticated clock_sync state. */
    struct in_addr known;
    int keep_rtcp_port = c->peer_from_rtcp &&
                         extract_ipv4(&c->peer_addr, (size_t)c->peer_len, &known) &&
                         known.s_addr == sin.sin_addr.s_addr;
    if (!keep_rtcp_port) {
        if (c->peer_from_rtcp) {
            c->peer_from_rtcp = 0;
            memset(&c->clock_sync, 0, sizeof(c->clock_sync));
        }
        sin.sin_port = htons(c->remote_port ? c->remote_port : CP_MH_DEFAULT_REMOTE_PORT);
        memcpy(&c->peer_addr, &sin, sizeof(sin));
        c->peer_len = (socklen_t)sizeof(sin);
        c->peer_valid = 1;
    }
    int ok = c->peer_valid;
    pthread_mutex_unlock(&c->lock);
    return ok;
}

void cp_mainhigh_control_poll_retries(cp_mainhigh_control *c, uint64_t now_ns)
{
    if (!c) return;
    uint16_t req_first[3];
    uint16_t req_count[3];
    unsigned req_n = 0;
    struct sockaddr_storage peer;
    socklen_t peer_len = 0;
    int fd = -1;

    pthread_mutex_lock(&c->lock);
    if (c->stop_flag || !c->peer_valid || c->fd < 0) {
        pthread_mutex_unlock(&c->lock);
        return;
    }
    if (c->seq_initialized) {
        prune_old_retx_locked(c, c->expected_seq);
    }
    /* Collect slots whose retry spacing elapsed (or staged tail slots with retries==0),
     * ordered oldest-first by seq. */
    unsigned due_idx[CP_MH_RETX_SLOTS];
    unsigned due_n = 0;
    for (unsigned i = 0; i < CP_MH_RETX_SLOTS; ++i) {
        if (!c->retx[i].used) continue;
        if (c->retx[i].retries >= CP_MH_RETX_MAX_RETRIES) continue;
        if (c->retx[i].retries > 0 &&
            now_ns < c->retx[i].last_sent_ns + CP_MH_RETX_MIN_GAP_NS) continue;
        due_idx[due_n++] = i;
    }
    /* Insertion sort due indices by modular distance behind expected_seq (oldest first). */
    for (unsigned i = 1; i < due_n; ++i) {
        unsigned key = due_idx[i];
        uint16_t key_age = (uint16_t)(c->expected_seq - c->retx[key].seq);
        unsigned j = i;
        while (j > 0) {
            uint16_t prev_age = (uint16_t)(c->expected_seq - c->retx[due_idx[j - 1]].seq);
            if (prev_age >= key_age) break;
            due_idx[j] = due_idx[j - 1];
            --j;
        }
        due_idx[j] = key;
    }
    unsigned pos = 0;
    while (pos < due_n && req_n < 3u) {
        uint16_t first = c->retx[due_idx[pos]].seq;
        uint16_t count = 1;
        int is_retry = c->retx[due_idx[pos]].retries > 0;
        c->retx[due_idx[pos]].retries++;
        c->retx[due_idx[pos]].last_sent_ns = now_ns;
        pos++;
        while (pos < due_n && count < CP_MH_RETX_MAX_COUNT &&
               c->retx[due_idx[pos]].seq == (uint16_t)(first + count)) {
            if (c->retx[due_idx[pos]].retries > 0) is_retry = 1;
            c->retx[due_idx[pos]].retries++;
            c->retx[due_idx[pos]].last_sent_ns = now_ns;
            count++;
            pos++;
        }
        req_first[req_n] = first;
        req_count[req_n] = count;
        req_n++;
        c->stats.retx_req_tx++;
        if (is_retry) c->stats.retx_retry_tx++;
    }
    if (req_n > 0) {
        peer = c->peer_addr;
        peer_len = c->peer_len;
        fd = c->fd;
    }
    pthread_mutex_unlock(&c->lock);

    for (unsigned r = 0; r < req_n; ++r) {
        send_retx_req_pkt(fd, &peer, peer_len, req_first[r], req_count[r]);
    }
}

void cp_mainhigh_control_on_rtp_seq(cp_mainhigh_control *c, uint16_t seq, uint64_t now_ns)
{
    if (!c) return;
    uint16_t req_first = 0;
    uint16_t req_count = 0;
    struct sockaddr_storage peer;
    socklen_t peer_len = 0;
    int fd = -1;
    int check_retries = 0;

    pthread_mutex_lock(&c->lock);
    if (c->stop_flag) {
        pthread_mutex_unlock(&c->lock);
        return;
    }
    if (!c->seq_initialized) {
        c->seq_initialized = 1;
        c->expected_seq = (uint16_t)(seq + 1u);
        pthread_mutex_unlock(&c->lock);
        return;
    }

    int16_t delta = (int16_t)(seq - c->expected_seq);
    if (delta == 0) {
        c->expected_seq = (uint16_t)(seq + 1u);
        clear_retx_seq_locked(c, seq);
        prune_old_retx_locked(c, c->expected_seq);
        if (c->peer_valid && c->fd >= 0) {
            for (unsigned i = 0; i < CP_MH_RETX_SLOTS; ++i) {
                if (c->retx[i].used && c->retx[i].retries < CP_MH_RETX_MAX_RETRIES &&
                    (c->retx[i].retries == 0 ||
                     now_ns >= c->retx[i].last_sent_ns + CP_MH_RETX_MIN_GAP_NS)) {
                    check_retries = 1;
                    break;
                }
            }
        }
        pthread_mutex_unlock(&c->lock);
        if (check_retries) cp_mainhigh_control_poll_retries(c, now_ns);
        return;
    }
    if (delta < 0) {
        /* Late/reordered packet arrived; clear from pending retransmit table. */
        clear_retx_seq_locked(c, seq);
        pthread_mutex_unlock(&c->lock);
        return;
    }
    if ((uint16_t)delta > CP_MH_MAX_JUMP) {
        /* Discontinuity/seek: resync cleanly without flooding retransmit requests. */
        memset(c->retx, 0, sizeof(c->retx));
        c->expected_seq = (uint16_t)(seq + 1u);
        pthread_mutex_unlock(&c->lock);
        return;
    }

    /* Small forward gap: send the first bounded chunk [first, first+count) now
     * and stage any remaining tail (up to CP_MH_RETX_SLOTS) for poll_retries. */
    uint16_t total_missing = (uint16_t)delta;
    if (total_missing > CP_MH_RETX_SLOTS) total_missing = (uint16_t)CP_MH_RETX_SLOTS;
    uint16_t immediate = total_missing;
    if (immediate > CP_MH_RETX_MAX_COUNT) immediate = (uint16_t)CP_MH_RETX_MAX_COUNT;
    uint16_t start_seq = c->expected_seq;
    c->expected_seq = (uint16_t)(seq + 1u);
    prune_old_retx_locked(c, c->expected_seq);

    if (c->peer_valid && c->fd >= 0) {
        uint16_t actual_count = 0;
        for (uint16_t i = 0; i < immediate; ++i) {
            uint16_t s = (uint16_t)(start_seq + i);
            if (track_retx_seq_locked(c, s, now_ns, 1)) {
                if (actual_count == 0) req_first = s;
                actual_count++;
            } else if (actual_count > 0) {
                break;
            }
        }
        for (uint16_t i = immediate; i < total_missing; ++i) {
            uint16_t s = (uint16_t)(start_seq + i);
            (void)track_retx_seq_locked(c, s, now_ns, 0);
        }
        if (actual_count > 0) {
            req_count = actual_count;
            peer = c->peer_addr;
            peer_len = c->peer_len;
            fd = c->fd;
            c->stats.retx_req_tx++;
        }
    }
    pthread_mutex_unlock(&c->lock);

    if (req_count > 0 && fd >= 0) {
        send_retx_req_pkt(fd, &peer, peer_len, req_first, req_count);
    }
}

void cp_mainhigh_control_snapshot(cp_mainhigh_control *c,
                                  struct cp_mh_clock_sync *sync_out,
                                  struct cp_mh_stats *stats_out)
{
    if (!c) return;
    pthread_mutex_lock(&c->lock);
    if (sync_out) *sync_out = c->clock_sync;
    if (stats_out) {
        *stats_out = c->stats;
        stats_out->remote_port = c->remote_port;
        stats_out->peer_valid = c->peer_valid;
    }
    pthread_mutex_unlock(&c->lock);
}
