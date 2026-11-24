/* Wi-Fi iAP2-over-CarPlay channel (AirPlay "iAPChannel": DataStream type 130 +
 * iAPSendMessage over AirPlay control/event channels).
 *
 * Protocol verified against Apple iOS 26.6 + LIVI iapTunnel.ts / cpStack.ts:
 *   1. Control SETUP: if phone proposes "iAPChannel" in request["features"],
 *      merge "iAPChannel" into response["enabledFeatures"].
 *   2. Stream SETUP: phone requests { type: 130, clientTypeUUID: E9459FD0-...,
 *      seed: <u64> }. Key = HKDF-SHA512(pair_shared, "DataStream-Salt<seed>",
 *      "DataStream-Output-Encryption-Key", 32). Response carries
 *      { type: 130, streamID: 1, dataPort: <ephemeral TCP port> }.
 *   3. Phone -> HU:
 *      - DataStream 130 TCP socket: [2B LE len][ChaCha20 cipher][16B Poly1305 tag]
 *        (AAD = 2B LE len, nonce = 8B LE counter from 0) -> APTransportPackage
 *        (32B BE header: [0..4]=size, [16..20]='comm') -> raw iAP2 bytes.
 *      - RTSP POST /command { type: "iAPSendMessage", params: { data: <bytes> } }.
 *   4. HU -> Phone:
 *      - AirPlay Event channel: AirPlayReceiverSessionSendCommand(session,
 *        { type: "iAPSendMessage", params: { data: CFData(raw iAP2) } }).
 *   5. Raw iAP2 bytes are relayed over loopback TCP 127.0.0.1:57344 to
 *      wireless-daemon, which runs the full iAP2 link + MFi auth + RGI/PASCD/
 *      VehicleStatus/NowPlaying/CoverArt stack without needing BT RFCOMM.
 */
#define _POSIX_C_SOURCE 200809L
#include "iap_channel.h"
#include "pairing.h"
#include "wireless_hook.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

DEFINE_LOG_MODULE(IAPCH);

#define IAP_MAX_FRAME_PLAIN  16384u
#define IAP_MAX_PACKAGE      (4u * 1024u * 1024u)
#define IAP_MAX_CIPHER_BUF   (64u * 1024u)
#define IAP_MAX_PLAIN_BUF    (IAP_MAX_PACKAGE + 1024u)
#define IAP_PENDING_RX_CAP   16384u

static void erase_mem(void *p, size_t n)
{
    volatile uint8_t *b = (volatile uint8_t *)p;
    while (n--) *b++ = 0;
}

static uint32_t iap_read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static void write_le64(uint8_t out[8], uint64_t v)
{
    for (unsigned i = 0; i < 8; ++i) out[i] = (uint8_t)(v >> (8u * i));
}

static int ensure_cap(uint8_t **buf, size_t *cap, size_t need, size_t limit)
{
    if (need <= *cap) return 0;
    if (need > limit) return -1;
    size_t next = *cap ? *cap : 4096u;
    while (next < need) {
        if (next >= limit / 2u) { next = limit; break; }
        next *= 2u;
    }
    if (next < need) return -1;
    uint8_t *nb = (uint8_t *)realloc(*buf, next);
    if (!nb) return -1;
    *buf = nb;
    *cap = next;
    return 0;
}

void cp_iap_parser_init(struct cp_iap_parser *p, const uint8_t key[32], cp_iap_open_fn open_fn)
{
    memset(p, 0, sizeof(*p));
    memcpy(p->key, key, 32);
    p->open_fn = open_fn;
}

void cp_iap_parser_free(struct cp_iap_parser *p)
{
    if (!p) return;
    if (p->cipher_buf) { erase_mem(p->cipher_buf, p->cipher_len); free(p->cipher_buf); }
    if (p->plain_buf)  { erase_mem(p->plain_buf, p->plain_len);  free(p->plain_buf); }
    erase_mem(p, sizeof(*p));
}

int cp_iap_parser_feed(struct cp_iap_parser *p, const uint8_t *data, size_t len,
                       cp_iap_deliver_fn deliver, void *ctx)
{
    if (!p || !p->open_fn || (!data && len)) return -1;
    if (len > 0) {
        if (ensure_cap(&p->cipher_buf, &p->cipher_cap, p->cipher_len + len, IAP_MAX_CIPHER_BUF) != 0)
            return -1;
        memcpy(p->cipher_buf + p->cipher_len, data, len);
        p->cipher_len += len;
    }

    /* Layer 1: decrypt complete NetSocketChaCha20Poly1305 frames. */
    size_t consumed = 0;
    while (p->cipher_len - consumed >= 2u) {
        const uint8_t *hdr = p->cipher_buf + consumed;
        uint16_t plen = (uint16_t)hdr[0] | ((uint16_t)hdr[1] << 8);
        if (plen > IAP_MAX_FRAME_PLAIN) return -1;
        size_t flen = 2u + (size_t)plen + 16u;
        if (p->cipher_len - consumed < flen) break;

        if (ensure_cap(&p->plain_buf, &p->plain_cap, p->plain_len + (size_t)plen, IAP_MAX_PLAIN_BUF) != 0)
            return -1;

        uint8_t nonce[8];
        write_le64(nonce, p->read_ctr);
        int err = p->open_fn(p->key, nonce, hdr, 2u,
                             hdr + 2u, (size_t)plen, hdr + 2u + (size_t)plen,
                             p->plain_buf + p->plain_len);
        if (err != 0) return -1;
        p->read_ctr++;
        p->plain_len += (size_t)plen;
        consumed += flen;
    }
    if (consumed > 0) {
        size_t rem = p->cipher_len - consumed;
        if (rem > 0) memmove(p->cipher_buf, p->cipher_buf + consumed, rem);
        p->cipher_len = rem;
    }

    /* Layer 2: parse APTransportPackage headers and emit 'comm' payloads. */
    size_t pcons = 0;
    while (p->plain_len - pcons >= CP_IAP_PKG_HEADER) {
        const uint8_t *pkg = p->plain_buf + pcons;
        uint32_t size = iap_read_be32(pkg);
        if (size < CP_IAP_PKG_HEADER || size > IAP_MAX_PACKAGE) return -1;
        if (p->plain_len - pcons < (size_t)size) break;
        uint32_t msg_type = iap_read_be32(pkg + 16u);
        size_t body_len = (size_t)size - CP_IAP_PKG_HEADER;
        if (msg_type == CP_IAP_MSG_TYPE_COMM && body_len > 0 && deliver) {
            if (deliver(pkg + CP_IAP_PKG_HEADER, body_len, ctx) != 0) return -1;
        }
        pcons += (size_t)size;
    }
    if (pcons > 0) {
        size_t rem = p->plain_len - pcons;
        if (rem > 0) memmove(p->plain_buf, p->plain_buf + pcons, rem);
        p->plain_len = rem;
    }
    return 0;
}

/* ── Runtime integration (stock210 CFLite + AirPlayReceiverSessionSendCommand) ─ */

#ifndef CP_IAP_CHANNEL_PARSER_ONLY

static struct {
    void *(*string)(void *, const char *, unsigned);
    int (*str_cstr)(const void *, char *, long, unsigned);
    int (*equal)(const void *, const void *);
    void *(*retain)(const void *);
    void (*release)(const void *);
    uint32_t (*type)(const void *), (*dict_type)(void), (*array_type)(void), (*data_type)(void);
    void *(*dict_create)(void *, long, const void *, const void *);
    void *(*dict_get)(const void *, const void *);
    void (*dict_set)(void *, const void *, const void *);
    int64_t (*dict_i64)(const void *, const void *, int *);
    void (*dict_set_i64)(void *, const void *, int64_t);
    int (*dict_set_cstr)(void *, const void *, const char *, size_t);
    void *(*arr_create)(void *, long, const void *);
    long (*arr_count)(const void *);
    void *(*arr_at)(const void *, long);
    void (*arr_append)(void *, const void *);
    void *(*data_create)(void *, const uint8_t *, long);
    const uint8_t *(*data_bytes)(const void *);
    long (*data_len)(const void *);
    int (*send_cmd)(void *, void *, void *, void *);
    void *dict_kcb, *dict_vcb, *arr_cb;
    int ready;
} icf;
static pthread_once_t icf_once = PTHREAD_ONCE_INIT;

static void resolve_icf(void)
{
#define R(m, n) *(void **)(&icf.m) = dlsym(RTLD_DEFAULT, n); if (!icf.m) return
    R(string, "CFStringCreateWithCString");
    R(str_cstr, "CFStringGetCString");
    R(equal, "CFEqual");
    R(retain, "CFRetain");
    R(release, "CFRelease");
    R(type, "CFGetTypeID");
    R(dict_type, "CFDictionaryGetTypeID");
    R(array_type, "CFArrayGetTypeID");
    R(data_type, "CFDataGetTypeID");
    R(dict_create, "CFDictionaryCreateMutable");
    R(dict_get, "CFDictionaryGetValue");
    R(dict_set, "CFDictionarySetValue");
    R(dict_i64, "CFDictionaryGetInt64");
    R(dict_set_i64, "CFDictionarySetInt64");
    R(dict_set_cstr, "CFDictionarySetCString");
    R(arr_create, "CFArrayCreateMutable");
    R(arr_count, "CFArrayGetCount");
    R(arr_at, "CFArrayGetValueAtIndex");
    R(arr_append, "CFArrayAppendValue");
    R(data_create, "CFDataCreate");
    R(data_bytes, "CFDataGetBytePtr");
    R(data_len, "CFDataGetLength");
    R(send_cmd, "AirPlayReceiverSessionSendCommand");
    R(dict_kcb, "kCFLDictionaryKeyCallBacksCFLTypes");
    R(dict_vcb, "kCFLDictionaryValueCallBacksCFLTypes");
    R(arr_cb, "kCFLArrayCallBacksCFLTypes");
#undef R
    icf.ready = 1;
}

static int icf_init(void)
{
    pthread_once(&icf_once, resolve_icf);
    return icf.ready;
}

static int array_contains_str(const void *arr, const char *needle)
{
    if (!arr || icf.type(arr) != icf.array_type()) return 0;
    void *tok = icf.string(NULL, needle, 0x08000100);
    if (!tok) return 0;
    long n = icf.arr_count(arr);
    int found = 0;
    for (long i = 0; i < n; ++i) {
        const void *item = icf.arr_at(arr, i);
        if (item && icf.equal(item, tok)) { found = 1; break; }
    }
    icf.release(tok);
    return found;
}

static void noop_send_completion(int status, void *response, void *ctx)
{
    (void)response;
    (void)ctx;
    if (status != 0) {
        LOG_WARN(LOG_MODULE, "iAPSendMessage event completion err=%d%s", status, ap_status(status));
    }
}

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static void *g_negotiated_session;

/* Staged DataStream 130 key between on_setup_request (media.c) and on_setup_response. */
static int g_staged;
static void *g_staged_session;
static uint8_t g_staged_key[32];
static uint64_t g_staged_seed;

/* Live iAPChannel worker state. */
static struct {
    int active;
    volatile int stop;
    uint32_t generation;
    void *session;
    uint8_t read_key[32];
    int listen_fd;
    int client_fd;
    int daemon_fd;
    int wake_pipe[2];
    pthread_t thread;
    int thread_created;
    /* Small pending buffer for iAPSendMessage received before daemon_fd connects. */
    uint8_t pending_rx[IAP_PENDING_RX_CAP];
    size_t pending_rx_len;
} g_ch = { .listen_fd = -1, .client_fd = -1, .daemon_fd = -1, .wake_pipe = { -1, -1 } };

static void close_fd(int *fd)
{
    if (*fd >= 0) { close(*fd); *fd = -1; }
}

static void wake_worker_locked(void)
{
    if (g_ch.wake_pipe[1] >= 0) {
        uint8_t b = 1;
        ssize_t r = write(g_ch.wake_pipe[1], &b, 1);
        (void)r;
    }
}

static int write_all_fd(int fd, const uint8_t *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static int connect_daemon_loopback(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)CP_IAP_DAEMON_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int open_listen_socket(uint16_t *out_port)
{
    /* Prefer dual-stack IPv6 (accepts both IPv6 link-local and IPv4-mapped);
     * fall back to IPv4 if QNX io-pkt refuses IPV6_V6ONLY=0. */
    int fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd >= 0) {
        int one = 1, zero = 0;
        (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof(zero)) == 0) {
            struct sockaddr_in6 a6;
            memset(&a6, 0, sizeof(a6));
            a6.sin6_family = AF_INET6;
            a6.sin6_addr = in6addr_any;
            a6.sin6_port = 0;
            if (bind(fd, (struct sockaddr *)&a6, sizeof(a6)) == 0 && listen(fd, 2) == 0) {
                socklen_t alen = sizeof(a6);
                if (getsockname(fd, (struct sockaddr *)&a6, &alen) == 0 && a6.sin6_port != 0) {
                    *out_port = ntohs(a6.sin6_port);
                    return fd;
                }
            }
        }
        close(fd);
    }
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a4;
    memset(&a4, 0, sizeof(a4));
    a4.sin_family = AF_INET;
    a4.sin_addr.s_addr = htonl(INADDR_ANY);
    a4.sin_port = 0;
    if (bind(fd, (struct sockaddr *)&a4, sizeof(a4)) != 0 || listen(fd, 2) != 0) {
        close(fd);
        return -1;
    }
    socklen_t alen = sizeof(a4);
    if (getsockname(fd, (struct sockaddr *)&a4, &alen) != 0 || a4.sin_port == 0) {
        close(fd);
        return -1;
    }
    *out_port = ntohs(a4.sin_port);
    return fd;
}

static int send_iap_event_to_phone(void *session, const uint8_t *bytes, size_t len)
{
    if (!session || !bytes || !len || !icf_init()) return kParamErr;
    void *params = icf.dict_create(NULL, 0, icf.dict_kcb, icf.dict_vcb);
    void *cmd = icf.dict_create(NULL, 0, icf.dict_kcb, icf.dict_vcb);
    void *cfdata = icf.data_create(NULL, bytes, (long)len);
    void *k_data = icf.string(NULL, "data", 0x08000100);
    void *k_params = icf.string(NULL, "params", 0x08000100);
    int rc = kNoMemoryErr;
    if (params && cmd && cfdata && k_data && k_params) {
        icf.dict_set(params, k_data, cfdata);
        if (icf.dict_set_cstr(cmd, "type", "iAPSendMessage", 14) == 0) {
            icf.dict_set(cmd, k_params, params);
            rc = icf.send_cmd(session, cmd, (void *)noop_send_completion, NULL);
        }
    }
    if (k_params) icf.release(k_params);
    if (k_data) icf.release(k_data);
    if (cfdata) icf.release(cfdata);
    if (params) icf.release(params);
    if (cmd) icf.release(cmd);
    return rc;
}

struct worker_deliver_ctx {
    int *daemon_fd;
    uint32_t gen;
};

static int worker_deliver_to_daemon(const uint8_t *bytes, size_t len, void *vctx)
{
    struct worker_deliver_ctx *c = (struct worker_deliver_ctx *)vctx;
    pthread_mutex_lock(&g_lock);
    int dfd = (g_ch.active && g_ch.generation == c->gen) ? g_ch.daemon_fd : -1;
    if (dfd >= 0) {
        if (write_all_fd(dfd, bytes, len) != 0) {
            LOG_WARN(LOG_MODULE, "daemon relay write failed errno=%d", errno);
            close_fd(&g_ch.daemon_fd);
            *c->daemon_fd = -1;
        }
    } else if (g_ch.active && g_ch.generation == c->gen &&
               g_ch.pending_rx_len + len <= IAP_PENDING_RX_CAP) {
        memcpy(g_ch.pending_rx + g_ch.pending_rx_len, bytes, len);
        g_ch.pending_rx_len += len;
    }
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static void *iap_channel_worker(void *arg)
{
    uint32_t gen = (uint32_t)(uintptr_t)arg;
    uint8_t key[32];
    int listen_fd, wake_fd;
    void *session = NULL;

    pthread_mutex_lock(&g_lock);
    if (!g_ch.active || g_ch.generation != gen) {
        pthread_mutex_unlock(&g_lock);
        return NULL;
    }
    memcpy(key, g_ch.read_key, 32);
    listen_fd = g_ch.listen_fd;
    wake_fd = g_ch.wake_pipe[0];
    session = g_ch.session ? icf.retain(g_ch.session) : NULL;
    pthread_mutex_unlock(&g_lock);

    struct cp_iap_parser parser;
    cp_iap_parser_init(&parser, key, cp_pair_open);
    erase_mem(key, sizeof(key));

    int client_fd = -1;
    int daemon_fd = -1;
    uint8_t buf[4096];

    LOG_INFO(LOG_MODULE, "iAPChannel worker started gen=%u", gen);

    for (;;) {
        pthread_mutex_lock(&g_lock);
        int stop = g_ch.stop || !g_ch.active || g_ch.generation != gen;
        pthread_mutex_unlock(&g_lock);
        if (stop) break;

        /* Ensure loopback relay to wireless-daemon is connected once DataStream
         * or an iAPSendMessage arrives (or proactively right after SETUP). */
        if (daemon_fd < 0 && (client_fd >= 0 || g_ch.pending_rx_len > 0)) {
            int dfd = connect_daemon_loopback();
            if (dfd >= 0) {
                daemon_fd = dfd;
                pthread_mutex_lock(&g_lock);
                if (g_ch.active && g_ch.generation == gen) {
                    g_ch.daemon_fd = dfd;
                    if (g_ch.pending_rx_len > 0) {
                        if (write_all_fd(dfd, g_ch.pending_rx, g_ch.pending_rx_len) != 0) {
                            close_fd(&g_ch.daemon_fd);
                            daemon_fd = -1;
                        }
                        g_ch.pending_rx_len = 0;
                    }
                } else {
                    close(dfd);
                    daemon_fd = -1;
                }
                pthread_mutex_unlock(&g_lock);
                if (daemon_fd >= 0) {
                    LOG_INFO(LOG_MODULE, "iAPChannel connected to wireless-daemon 127.0.0.1:%u gen=%u",
                             CP_IAP_DAEMON_PORT, gen);
                }
            }
        }

        struct pollfd pfds[4];
        nfds_t nfds = 0;
        int idx_wake = -1, idx_listen = -1, idx_client = -1, idx_daemon = -1;

        idx_wake = (int)nfds;
        pfds[nfds].fd = wake_fd; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++;

        if (listen_fd >= 0 && client_fd < 0) {
            idx_listen = (int)nfds;
            pfds[nfds].fd = listen_fd; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++;
        }
        if (client_fd >= 0) {
            idx_client = (int)nfds;
            pfds[nfds].fd = client_fd; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++;
        }
        if (daemon_fd >= 0) {
            idx_daemon = (int)nfds;
            pfds[nfds].fd = daemon_fd; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++;
        }

        int pr = poll(pfds, nfds, daemon_fd < 0 ? 250 : 1000);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;

        if (idx_wake >= 0 && (pfds[idx_wake].revents & (POLLIN | POLLHUP | POLLERR))) {
            uint8_t drain[32];
            ssize_t r = read(wake_fd, drain, sizeof(drain));
            (void)r;
            continue;
        }

        if (idx_listen >= 0 && (pfds[idx_listen].revents & POLLIN)) {
            int cfd = accept(listen_fd, NULL, NULL);
            if (cfd >= 0) {
                int one = 1;
                (void)setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                client_fd = cfd;
                pthread_mutex_lock(&g_lock);
                if (g_ch.active && g_ch.generation == gen) g_ch.client_fd = cfd;
                pthread_mutex_unlock(&g_lock);
                LOG_INFO(LOG_MODULE, "iAPChannel DataStream 130 phone connected gen=%u fd=%d", gen, cfd);
                /* Immediately connect to wireless-daemon so it sends iAP2 marker! */
                if (daemon_fd < 0) {
                    int dfd = connect_daemon_loopback();
                    if (dfd >= 0) {
                        daemon_fd = dfd;
                        pthread_mutex_lock(&g_lock);
                        if (g_ch.active && g_ch.generation == gen) {
                            g_ch.daemon_fd = dfd;
                            if (g_ch.pending_rx_len > 0) {
                                if (write_all_fd(dfd, g_ch.pending_rx, g_ch.pending_rx_len) != 0) {
                                    close_fd(&g_ch.daemon_fd);
                                    daemon_fd = -1;
                                }
                                g_ch.pending_rx_len = 0;
                            }
                        } else {
                            close(dfd);
                            daemon_fd = -1;
                        }
                        pthread_mutex_unlock(&g_lock);
                        if (daemon_fd >= 0) {
                            LOG_INFO(LOG_MODULE, "iAPChannel connected to wireless-daemon 127.0.0.1:%u gen=%u",
                                     CP_IAP_DAEMON_PORT, gen);
                        }
                    }
                }
            }
        }

        if (idx_client >= 0 && (pfds[idx_client].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = recv(client_fd, buf, sizeof(buf), 0);
            if (n <= 0) {
                if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
                LOG_INFO(LOG_MODULE, "iAPChannel DataStream 130 closed gen=%u n=%zd", gen, n);
                pthread_mutex_lock(&g_lock);
                if (g_ch.client_fd == client_fd) g_ch.client_fd = -1;
                pthread_mutex_unlock(&g_lock);
                close(client_fd);
                client_fd = -1;
                break;
            }
            struct worker_deliver_ctx dctx = { &daemon_fd, gen };
            if (cp_iap_parser_feed(&parser, buf, (size_t)n, worker_deliver_to_daemon, &dctx) != 0) {
                LOG_WARN(LOG_MODULE, "iAPChannel DataStream 130 decrypt/parse failed gen=%u", gen);
                pthread_mutex_lock(&g_lock);
                if (g_ch.client_fd == client_fd) g_ch.client_fd = -1;
                pthread_mutex_unlock(&g_lock);
                close(client_fd);
                client_fd = -1;
                break;
            }
        }

        if (idx_daemon >= 0 && (pfds[idx_daemon].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = recv(daemon_fd, buf, sizeof(buf), 0);
            if (n <= 0) {
                if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
                LOG_WARN(LOG_MODULE, "iAPChannel daemon relay closed gen=%u n=%zd", gen, n);
                pthread_mutex_lock(&g_lock);
                if (g_ch.daemon_fd == daemon_fd) g_ch.daemon_fd = -1;
                pthread_mutex_unlock(&g_lock);
                close(daemon_fd);
                daemon_fd = -1;
                continue;
            }
            int rc = send_iap_event_to_phone(session, buf, (size_t)n);
            if (rc != 0) {
                LOG_WARN(LOG_MODULE, "iAPChannel iAPSendMessage send failed rc=%d%s len=%zd",
                         rc, ap_status(rc), n);
            }
        }
    }

    cp_iap_parser_free(&parser);
    if (client_fd >= 0) {
        pthread_mutex_lock(&g_lock);
        if (g_ch.client_fd == client_fd) g_ch.client_fd = -1;
        pthread_mutex_unlock(&g_lock);
        close(client_fd);
    }
    if (daemon_fd >= 0) {
        pthread_mutex_lock(&g_lock);
        if (g_ch.daemon_fd == daemon_fd) g_ch.daemon_fd = -1;
        pthread_mutex_unlock(&g_lock);
        close(daemon_fd);
    }
    if (session) icf.release(session);
    LOG_INFO(LOG_MODULE, "iAPChannel worker exited gen=%u", gen);
    return NULL;
}

static void stop_worker_locked_and_join(void)
{
    int had_thread = g_ch.thread_created;
    pthread_t th = g_ch.thread;
    g_ch.stop = 1;
    g_ch.active = 0;
    wake_worker_locked();
    if (g_ch.client_fd >= 0) shutdown(g_ch.client_fd, SHUT_RDWR);
    if (g_ch.daemon_fd >= 0) shutdown(g_ch.daemon_fd, SHUT_RDWR);
    pthread_mutex_unlock(&g_lock);

    if (had_thread) pthread_join(th, NULL);

    pthread_mutex_lock(&g_lock);
    close_fd(&g_ch.listen_fd);
    close_fd(&g_ch.client_fd);
    close_fd(&g_ch.daemon_fd);
    close_fd(&g_ch.wake_pipe[0]);
    close_fd(&g_ch.wake_pipe[1]);
    if (g_ch.session) {
        void *old = g_ch.session;
        g_ch.session = NULL;
        pthread_mutex_unlock(&g_lock);
        icf.release(old);
        pthread_mutex_lock(&g_lock);
    }
    erase_mem(g_ch.read_key, sizeof(g_ch.read_key));
    g_ch.pending_rx_len = 0;
    g_ch.thread_created = 0;
    g_ch.stop = 0;
}

int cp_iap_channel_stage(void *session, const uint8_t read_key[32], uint64_t seed)
{
    if (!session || !read_key) return kParamErr;
    pthread_mutex_lock(&g_lock);
    g_staged = 1;
    g_staged_session = session;
    memcpy(g_staged_key, read_key, 32);
    g_staged_seed = seed;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

void cp_iap_channel_clear_staged(void *session)
{
    pthread_mutex_lock(&g_lock);
    if (!session || g_staged_session == session) {
        g_staged = 0;
        g_staged_session = NULL;
        erase_mem(g_staged_key, sizeof(g_staged_key));
        g_staged_seed = 0;
    }
    pthread_mutex_unlock(&g_lock);
}

int cp_iap_channel_is_negotiated(void *session)
{
    int yes;
    pthread_mutex_lock(&g_lock);
    yes = (session != NULL && g_negotiated_session == session);
    pthread_mutex_unlock(&g_lock);
    return yes;
}

void cp_iap_channel_on_setup_response(hook_setup_ctx_t *setup)
{
    if (!setup || !setup->session || !cp_dio_owner_is_wireless() || !icf_init()) return;
    if (setup->result != 0 || !setup->response) {
        cp_iap_channel_clear_staged(setup->session);
        return;
    }

    /* 1. Control SETUP: negotiate "iAPChannel" when phone proposes it. */
    void *k_feats = icf.string(NULL, "features", 0x08000100);
    const void *req_feats = (k_feats && setup->request) ? icf.dict_get(setup->request, k_feats) : NULL;
    if (k_feats) icf.release(k_feats);
    if (req_feats && array_contains_str(req_feats, "iAPChannel")) {
        void *k_enab = icf.string(NULL, "enabledFeatures", 0x08000100);
        if (k_enab) {
            const void *existing = icf.dict_get(setup->response, k_enab);
            if (!array_contains_str(existing, "iAPChannel")) {
                void *merged = icf.arr_create(NULL, 0, icf.arr_cb);
                void *tok = icf.string(NULL, "iAPChannel", 0x08000100);
                if (merged && tok) {
                    if (existing && icf.type(existing) == icf.array_type()) {
                        long n = icf.arr_count(existing);
                        for (long i = 0; i < n; ++i) icf.arr_append(merged, icf.arr_at(existing, i));
                    }
                    icf.arr_append(merged, tok);
                    icf.dict_set(setup->response, k_enab, merged);
                }
                if (tok) icf.release(tok);
                if (merged) icf.release(merged);
            }
            icf.release(k_enab);
            pthread_mutex_lock(&g_lock);
            g_negotiated_session = setup->session;
            pthread_mutex_unlock(&g_lock);
            LOG_INFO(LOG_MODULE, "control SETUP: enabledFeatures += iAPChannel session=%p", setup->session);
        }
    }

    /* 2. Stream SETUP type 130: bring up DataStream TCP listener + worker. */
    uint8_t key[32];
    uint64_t seed = 0;
    int have_staged = 0;
    pthread_mutex_lock(&g_lock);
    if (g_staged && g_staged_session == setup->session) {
        memcpy(key, g_staged_key, 32);
        seed = g_staged_seed;
        g_staged = 0;
        g_staged_session = NULL;
        erase_mem(g_staged_key, sizeof(g_staged_key));
        g_staged_seed = 0;
        have_staged = 1;
    }
    pthread_mutex_unlock(&g_lock);
    if (!have_staged) return;

    uint16_t port = 0;
    int lfd = open_listen_socket(&port);
    if (lfd < 0) {
        erase_mem(key, sizeof(key));
        LOG_ERROR(LOG_MODULE, "iAPChannel listen socket failed errno=%d", errno);
        setup->result = kNoResourcesErr;
        return;
    }

    int wpipe[2] = { -1, -1 };
    if (pipe(wpipe) != 0) {
        close(lfd);
        erase_mem(key, sizeof(key));
        setup->result = kNoResourcesErr;
        return;
    }
    (void)fcntl(wpipe[0], F_SETFL, O_NONBLOCK);
    (void)fcntl(wpipe[1], F_SETFL, O_NONBLOCK);

    pthread_mutex_lock(&g_lock);
    if (g_ch.thread_created || g_ch.active) {
        stop_worker_locked_and_join();
    }
    g_ch.generation++;
    if (g_ch.generation == 0) g_ch.generation = 1;
    uint32_t gen = g_ch.generation;
    g_ch.active = 1;
    g_ch.stop = 0;
    g_ch.session = icf.retain(setup->session);
    memcpy(g_ch.read_key, key, 32);
    erase_mem(key, sizeof(key));
    g_ch.listen_fd = lfd;
    g_ch.client_fd = -1;
    g_ch.daemon_fd = -1;
    g_ch.wake_pipe[0] = wpipe[0];
    g_ch.wake_pipe[1] = wpipe[1];
    g_ch.pending_rx_len = 0;
    int terr = pthread_create(&g_ch.thread, NULL, iap_channel_worker, (void *)(uintptr_t)gen);
    if (terr == 0) {
        g_ch.thread_created = 1;
    } else {
        g_ch.active = 0;
        close_fd(&g_ch.listen_fd);
        close_fd(&g_ch.wake_pipe[0]);
        close_fd(&g_ch.wake_pipe[1]);
        void *old = g_ch.session;
        g_ch.session = NULL;
        erase_mem(g_ch.read_key, sizeof(g_ch.read_key));
        pthread_mutex_unlock(&g_lock);
        if (old) icf.release(old);
        LOG_ERROR(LOG_MODULE, "iAPChannel worker pthread_create failed err=%d", terr);
        setup->result = kNoResourcesErr;
        return;
    }
    pthread_mutex_unlock(&g_lock);

    /* Append { type: 130, streamID: 1, dataPort: port } to response["streams"]. */
    void *k_streams = icf.string(NULL, "streams", 0x08000100);
    void *entry = icf.dict_create(NULL, 0, icf.dict_kcb, icf.dict_vcb);
    if (!k_streams || !entry) {
        if (k_streams) icf.release(k_streams);
        if (entry) icf.release(entry);
        setup->result = kNoMemoryErr;
        return;
    }
    void *k_type = icf.string(NULL, "type", 0x08000100);
    void *k_sid  = icf.string(NULL, "streamID", 0x08000100);
    void *k_port = icf.string(NULL, "dataPort", 0x08000100);
    if (k_type) { icf.dict_set_i64(entry, k_type, CP_IAP_STREAM_TYPE); icf.release(k_type); }
    if (k_sid)  { icf.dict_set_i64(entry, k_sid, 1); icf.release(k_sid); }
    if (k_port) { icf.dict_set_i64(entry, k_port, (int64_t)port); icf.release(k_port); }

    void *streams = icf.dict_get(setup->response, k_streams);
    if (streams && icf.type(streams) == icf.array_type()) {
        icf.arr_append(streams, entry);
    } else {
        void *arr = icf.arr_create(NULL, 0, icf.arr_cb);
        if (arr) {
            icf.arr_append(arr, entry);
            icf.dict_set(setup->response, k_streams, arr);
            icf.release(arr);
        }
    }
    icf.release(entry);
    icf.release(k_streams);
    LOG_INFO(LOG_MODULE, "SETUP iAPChannel (type 130) ready dataPort=%u seed=%llu gen=%u",
             (unsigned)port, (unsigned long long)seed, gen);
}

void cp_iap_channel_on_control(hook_control_ctx_t *control)
{
    if (!control || !control->command || !cp_dio_owner_is_wireless() || !icf_init()) return;
    char cmd[64];
    if (!icf.str_cstr(control->command, cmd, (long)sizeof(cmd), 0x08000100)) return;

    if (strcmp(cmd, "iAPSendMessage") == 0) {
        control->handled = 1;
        control->result = 0;
        if (!control->params || icf.type(control->params) != icf.dict_type()) return;
        void *k_data = icf.string(NULL, "data", 0x08000100);
        const void *cfdata = k_data ? icf.dict_get(control->params, k_data) : NULL;
        if (k_data) icf.release(k_data);
        if (!cfdata || icf.type(cfdata) != icf.data_type()) return;
        const uint8_t *bytes = icf.data_bytes(cfdata);
        long n = icf.data_len(cfdata);
        if (!bytes || n <= 0) return;

        pthread_mutex_lock(&g_lock);
        if (g_ch.active) {
            if (g_ch.daemon_fd >= 0) {
                if (write_all_fd(g_ch.daemon_fd, bytes, (size_t)n) != 0) {
                    LOG_WARN(LOG_MODULE, "iAPSendMessage relay write failed errno=%d", errno);
                    close_fd(&g_ch.daemon_fd);
                }
            } else if (g_ch.pending_rx_len + (size_t)n <= IAP_PENDING_RX_CAP) {
                memcpy(g_ch.pending_rx + g_ch.pending_rx_len, bytes, (size_t)n);
                g_ch.pending_rx_len += (size_t)n;
                wake_worker_locked();
            }
        }
        pthread_mutex_unlock(&g_lock);
        return;
    }

    if (strcmp(cmd, "disableBluetooth") == 0) {
        if (!cp_iap_channel_is_negotiated(control->session)) {
            /* Safety fallback: if phone did not negotiate iAPChannel, suppress
             * stock CDIOManager disableBluetooth so BT RFCOMM stays alive for RGI/PASCD. */
            LOG_WARN(LOG_MODULE, "suppressing disableBluetooth (iAPChannel not negotiated; keeping BT RFCOMM)");
            control->handled = 1;
            control->result = 0;
        } else {
            LOG_INFO(LOG_MODULE, "allowing disableBluetooth (iAPChannel active over Wi-Fi)");
        }
    }
}

void cp_iap_channel_teardown(void *session, void *request)
{
    int stop = (request == NULL);
    if (!stop && request && icf_init()) {
        void *k_streams = icf.string(NULL, "streams", 0x08000100);
        const void *arr = k_streams ? icf.dict_get(request, k_streams) : NULL;
        if (k_streams) icf.release(k_streams);
        if (arr && icf.type(arr) == icf.array_type()) {
            void *k_type = icf.string(NULL, "type", 0x08000100);
            long n = icf.arr_count(arr);
            for (long i = 0; i < n && k_type; ++i) {
                const void *d = icf.arr_at(arr, i);
                if (d && icf.type(d) == icf.dict_type() &&
                    icf.dict_i64(d, k_type, NULL) == CP_IAP_STREAM_TYPE) {
                    stop = 1;
                    break;
                }
            }
            if (k_type) icf.release(k_type);
        }
    }
    if (!stop) return;

    pthread_mutex_lock(&g_lock);
    if (!request && (!session || g_negotiated_session == session)) {
        g_negotiated_session = NULL;
    }
    if (!session || g_staged_session == session) {
        g_staged = 0;
        g_staged_session = NULL;
        erase_mem(g_staged_key, sizeof(g_staged_key));
        g_staged_seed = 0;
    }
    if ((g_ch.active || g_ch.thread_created) && (!session || g_ch.session == session)) {
        stop_worker_locked_and_join();
    }
    pthread_mutex_unlock(&g_lock);
}

void cp_iap_channel_shutdown(void)
{
    cp_iap_channel_teardown(NULL, NULL);
}

#endif /* !CP_IAP_CHANNEL_PARSER_ONLY */
