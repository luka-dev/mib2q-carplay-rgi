/* Wi-Fi iAP2-over-CarPlay channel (AirPlay "iAPChannel": DataStream type 130 +
 * iAPSendMessage over AirPlay control/event channels).
 *
 * Protocol verified against Apple iOS 26.6 + LIVI iapTunnel.ts / cpStack.ts:
 *   1. Control SETUP: if phone proposes "iAPChannel" in request["features"],
 *      merge "iAPChannel" into response["enabledFeatures"] and start the
 *      per-session relay worker (waiting for RTSP RECORD before dialling daemon).
 *   2. Stream SETUP: phone requests { type: 130, clientTypeUUID: E9459FD0-...,
 *      seed: <u64> }. Key = HKDF-SHA512(pair_shared, "DataStream-Salt<seed>",
 *      "DataStream-Output-Encryption-Key", 32). Bind a fixed PF-allowed TCP port
 *      (6200 / 6100 / 5010, AF_INET mandatory + AF_INET6 V6ONLY best-effort) and
 *      reply { type: 130, streamID: 1, dataPort: <port> }.
 *   3. RTSP RECORD: enables loopback relay connection to wireless-daemon on
 *      127.0.0.1:57344 (after a 100 ms settle so RECORD 200 OK flushes first,
 *      matching LIVI cpStack.ts:461-474).
 *   4. Phone -> HU:
 *      - DataStream 130 TCP socket: [2B LE len][ChaCha20 cipher][16B Poly1305 tag]
 *        (AAD = 2B LE len, nonce = 8B LE counter from 0) -> APTransportPackage
 *        (32B BE header: [0..4]=size, [16..20]='comm') -> raw iAP2 bytes.
 *      - RTSP POST /command { type: "iAPSendMessage", params: { data: <bytes> } }.
 *      Worker is the SOLE owner of all sockets; control callbacks only enqueue
 *      into a bounded ring buffer and wake the worker pipe (zero blocking I/O
 *      under g_lock, zero cross-thread close).
 *   5. HU -> Phone:
 *      - AirPlay Event channel: AirPlayReceiverSessionSendCommand(session,
 *        { type: "iAPSendMessage", params: { data: CFData(raw iAP2) } }),
 *        passing a real CFStringRef key for "type" (MU1316 libairplay.so
 *        CFDictionarySetCString 0x56b40/0x56b7c passes key directly to
 *        CFDictionarySetValue).
 *   6. disableBluetooth safety gate: allows stock disableBluetooth ONLY once
 *      the worker is live for this session, loopback daemon is connected, >=1
 *      outbound iAPSendMessage completed with status=0, and >=1 inbound phone
 *      payload has been received. Otherwise suppresses so BT RFCOMM stays alive.
 *      It is also held until IAP_DISABLE_BT_HOLD_MS after RECORD: the iPhone
 *      starts the music 1-3 s after RECORD, and in a car it once paused itself
 *      right after losing Bluetooth in that moment (a suspicion, not proven).
 */
#define _POSIX_C_SOURCE 200809L
#include "iap_channel.h"
#include "pairing.h"
#include "wireless_hook.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

DEFINE_LOG_MODULE(IAPCH);

#define IAP_MAX_FRAME_PLAIN  16384u
#define IAP_MAX_PACKAGE      (4u * 1024u * 1024u)
#define IAP_MAX_CIPHER_BUF   (64u * 1024u)
#define IAP_MAX_PLAIN_BUF    (IAP_MAX_PACKAGE + 1024u)
#define IAP_RX_RING_CAP      32768u
#define IAP_RECORD_SETTLE_MS 100u
/* wireless-daemon drops the RFCOMM link later still (RFCOMM_DISCONNECT_HOLD_MS), so that a
 * log tells the two apart when music stops after one of them. */
#ifndef IAP_DISABLE_BT_HOLD_MS
#define IAP_DISABLE_BT_HOLD_MS 8000u
#endif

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
        if (len > IAP_MAX_CIPHER_BUF - p->cipher_len) return -1;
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
        uint8_t dummy_plain = 0;
        uint8_t *plain_dst = plen ? (p->plain_buf + p->plain_len) : &dummy_plain;
        write_le64(nonce, p->read_ctr);
        int err = p->open_fn(p->key, nonce, hdr, 2u,
                             hdr + 2u, (size_t)plen, hdr + 2u + (size_t)plen,
                             plain_dst);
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

/* Fixed TCP ports already admitted on uap0 by wireless/firewall/build_offline.py
 * (pass in quick on $wlan_if proto tcp ... port { 5000:5001, 5010, ..., 6100, 6200 }).
 * Never fall back to ephemeral port 0, which hits pf block-in-quick! */
static const uint16_t IAP_PF_PORTS[] = { 6200u, 6100u, 5010u };

static uint64_t iap_monotonic_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static struct {
    void *(*string)(void *, const char *, unsigned);
    uint8_t (*str_cstr)(const void *, char *, int, unsigned);
    uint8_t (*equal)(const void *, const void *);
    void *(*retain)(const void *);
    void (*release)(const void *);
    uint32_t (*type)(const void *), (*dict_type)(void), (*array_type)(void), (*data_type)(void);
    void *(*dict_create)(void *, int, const void *, const void *);
    void *(*dict_get)(const void *, const void *);
    void (*dict_set)(void *, const void *, const void *);
    int64_t (*dict_i64)(const void *, const void *, int *);
    int (*dict_set_i64)(void *, const void *, int64_t);
    /* Pinned MU1316 libairplay.so 0x56b2c..0x56b88: arg2 (key) MUST be a CFStringRef! */
    int (*dict_set_cstr)(void *, const void *cf_key, const char *, size_t);
    void *(*arr_create)(void *, int, const void *);
    int (*arr_count)(const void *);
    void *(*arr_at)(const void *, int);
    void (*arr_append)(void *, const void *);
    void *(*data_create)(void *, const uint8_t *, int);
    const uint8_t *(*data_bytes)(const void *);
    int (*data_len)(const void *);
    int (*send_cmd)(void *, void *, void *, void *);
    int (*sess_ctrl)(void *, uint32_t, const void *, const void *, const void *, void **);
    void *dict_kcb, *dict_vcb, *arr_cb;
    int ready;
} icf;
static pthread_once_t icf_once = PTHREAD_ONCE_INIT;

static void resolve_icf(void)
{
#define R(m, n) do { HOOK_LOAD_SYM(icf.m, RTLD_DEFAULT, n); if (!icf.m) return; } while (0)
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
    /* Optional: real stock AirPlayReceiverSessionControl for deferred disableBluetooth replay.
     * Production MUST use RTLD_NEXT so replaying on http_queue never recurses through our
     * own exported AirPlayReceiverSessionControl wrapper. */
#ifdef CP_IAP_CHANNEL_TEST_SESS_CTRL
    HOOK_LOAD_SYM(icf.sess_ctrl, RTLD_DEFAULT, "AirPlayReceiverSessionControl");
#else
    HOOK_LOAD_SYM(icf.sess_ctrl, RTLD_NEXT, "AirPlayReceiverSessionControl");
#endif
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

static pthread_mutex_t g_lifecycle_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static void *g_negotiated_session;
static void (*g_tick_fn)(void);
static int (*g_async_http_fn)(void (*)(void *), void *);

/* Staged DataStream 130 key between on_setup_request (media.c) and on_setup_response. */
static int g_staged;
static void *g_staged_session;
static uint8_t g_staged_key[32];
static uint64_t g_staged_seed;

/* Live iAPChannel shared state.
 * INVARIANT: the worker thread is the SOLE owner of all runtime socket FDs
 * (listen_fd4, listen_fd6, client_fd, daemon_fd). Other threads NEVER read,
 * write, shutdown, or close them — they only hand off newly created listen FDs
 * via pending_ds_ready, signal pending_ds_clear on scoped type-130 TEARDOWN,
 * or enqueue bytes into rx_ring + wake_pipe[1].
 * Lifecycle transitions (start/stop/join) are serialized by g_lifecycle_lock. */
static struct {
    int active;
    int stop;
    uint32_t generation;
    uint32_t daemon_conn_gen;
    void *session;
    int record_seen;
    uint64_t record_at_ms;
    int daemon_connected;
    uint32_t tx_ok_count;
    uint32_t rx_from_phone_count;
    /* Deferred disableBluetooth captured before iAPChannel reached tx>0 && rx>0. */
    int pending_disable_bt;
    int disable_bt_scheduled;
    uint32_t disable_bt_flags;
    void *disable_bt_qual;
    void *disable_bt_params;
    /* Pending DataStream 130 listener handoff / scoped teardown -> worker. */
    int pending_ds_ready;
    int pending_ds_clear;
    int pending_listen4;
    int pending_listen6;
    uint8_t pending_key[32];
    /* Bounded ring buffer for phone->daemon bytes from iAPSendMessage control path. */
    uint8_t rx_ring[IAP_RX_RING_CAP];
    size_t rx_head;
    size_t rx_len;
    uint32_t rx_dropped;
    int wake_pipe[2];
    pthread_t thread;
    int thread_created;
} g_ch = {
    .pending_listen4 = -1,
    .pending_listen6 = -1,
    .wake_pipe = { -1, -1 }
};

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

static int rx_ring_push_locked(const uint8_t *bytes, size_t len)
{
    if (len == 0 || len > IAP_RX_RING_CAP - g_ch.rx_len) {
        if (g_ch.rx_dropped == 0) {
            LOG_WARN(LOG_MODULE, "iAPChannel rx ring full (len=%zu free=%zu); dropping",
                     len, IAP_RX_RING_CAP - g_ch.rx_len);
        }
        g_ch.rx_dropped++;
        return -1;
    }
    size_t tail = (g_ch.rx_head + g_ch.rx_len) % IAP_RX_RING_CAP;
    size_t first = IAP_RX_RING_CAP - tail;
    if (first > len) first = len;
    memcpy(g_ch.rx_ring + tail, bytes, first);
    if (len > first) memcpy(g_ch.rx_ring, bytes + first, len - first);
    g_ch.rx_len += len;
    return 0;
}

static size_t rx_ring_pop_locked(uint8_t *out, size_t cap)
{
    size_t n = g_ch.rx_len < cap ? g_ch.rx_len : cap;
    if (!n) return 0;
    size_t first = IAP_RX_RING_CAP - g_ch.rx_head;
    if (first > n) first = n;
    memcpy(out, g_ch.rx_ring + g_ch.rx_head, first);
    if (n > first) memcpy(out + first, g_ch.rx_ring, n - first);
    g_ch.rx_head = (g_ch.rx_head + n) % IAP_RX_RING_CAP;
    g_ch.rx_len -= n;
    if (g_ch.rx_len == 0) g_ch.rx_head = 0;
    return n;
}

/* Caller holds g_lock. Milliseconds until disableBluetooth may reach the iPhone, 0 = now. */
static uint32_t disable_bt_hold_left_locked(void)
{
    if (!g_ch.record_seen) return IAP_DISABLE_BT_HOLD_MS;
    uint64_t elapsed = iap_monotonic_ms() - g_ch.record_at_ms;
    return elapsed >= IAP_DISABLE_BT_HOLD_MS ? 0 : (uint32_t)(IAP_DISABLE_BT_HOLD_MS - elapsed);
}

struct replay_bt_job {
    uint32_t gen;
    uint32_t conn_gen;
};

/* Replay any deferred disableBluetooth strictly asynchronously on AirPlay's
 * serial http_queue (never from iap_channel_worker and never synchronously).
 * In stock MHI2Q dio_manager, s_serverCopyPropertyCallback, s_sessionCopyProperty,
 * and s_handleSessionControl all share one CDIOManager signal (manager+0x190/+0x191)
 * and result slot (+0x1f0/+0x1f4); calling AirPlayReceiverSessionControl off-queue
 * races with SETUP's playbackAllowed wait, steals its cond_signal, and deadlocks
 * http_queue until the 30 s AirPlay watchdog crashes dio_manager.
 * Running on http_queue also serializes replay with TEARDOWN and session swaps. */
static void iap_replay_disable_bt_on_queue(void *ctx)
{
    struct replay_bt_job *job = (struct replay_bt_job *)ctx;
    if (!job) return;
    uint32_t target_gen = job->gen;
    uint32_t target_conn_gen = job->conn_gen;
    free(job);

    if (!cp_dio_owner_is_wireless() || !icf_init()) return;

    int replay_bt = 0;
    uint32_t bt_flags = 0, bt_tx = 0, bt_rx = 0;
    void *sess = NULL, *bt_qual = NULL, *bt_params = NULL;

    pthread_mutex_lock(&g_lock);
    if (g_ch.active && g_ch.generation == target_gen &&
        g_ch.daemon_connected && g_ch.daemon_conn_gen == target_conn_gen &&
        g_ch.session != NULL && g_ch.pending_disable_bt &&
        g_ch.tx_ok_count > 0 && g_ch.rx_from_phone_count > 0) {
        replay_bt = 1;
        g_ch.pending_disable_bt = 0;
        g_ch.disable_bt_scheduled = 0;
        bt_flags = g_ch.disable_bt_flags;
        bt_qual = g_ch.disable_bt_qual;
        bt_params = g_ch.disable_bt_params;
        g_ch.disable_bt_flags = 0;
        g_ch.disable_bt_qual = NULL;
        g_ch.disable_bt_params = NULL;
        bt_tx = g_ch.tx_ok_count;
        bt_rx = g_ch.rx_from_phone_count;
        sess = icf.retain(g_ch.session);
    } else if (g_ch.generation == target_gen && g_ch.daemon_conn_gen == target_conn_gen) {
        g_ch.disable_bt_scheduled = 0;
    }
    pthread_mutex_unlock(&g_lock);

    if (!replay_bt) return;

    int rc = kNotHandledErr;
    if (icf.sess_ctrl && sess) {
        void *cf_cmd = icf.string(NULL, "disableBluetooth", 0x08000100);
        if (cf_cmd) {
            rc = icf.sess_ctrl(sess, bt_flags, cf_cmd, bt_qual, bt_params, NULL);
            icf.release(cf_cmd);
        }
    }
    if (bt_qual) icf.release(bt_qual);
    if (bt_params) icf.release(bt_params);
    if (sess) icf.release(sess);
    (void)rc;
    (void)bt_tx;
    (void)bt_rx;
    LOG_WARN(LOG_MODULE,
             "replayed deferred disableBluetooth on http_queue (iAPChannel proven daemon=1 tx=%u rx=%u rc=%d)",
             bt_tx, bt_rx, rc);
}

/* Caller holds g_lock. If bidirectional proof is complete for an armed deferred
 * disableBluetooth, allocates a one-shot replay job for dispatch after unlock. */
static void maybe_schedule_disable_bt_replay_locked(
    int (**out_fn)(void (*)(void *), void *),
    struct replay_bt_job **out_job)
{
    *out_fn = NULL;
    *out_job = NULL;
    if (!g_ch.active || !g_ch.daemon_connected || !g_ch.session ||
        !g_ch.pending_disable_bt || g_ch.disable_bt_scheduled ||
        g_ch.tx_ok_count == 0 || g_ch.rx_from_phone_count == 0 ||
        disable_bt_hold_left_locked() != 0 || !g_async_http_fn) {
        return;
    }
    struct replay_bt_job *job = (struct replay_bt_job *)malloc(sizeof(*job));
    if (!job) return;
    job->gen = g_ch.generation;
    job->conn_gen = g_ch.daemon_conn_gen;
    g_ch.disable_bt_scheduled = 1;
    *out_fn = g_async_http_fn;
    *out_job = job;
}

static void dispatch_disable_bt_replay(
    int (*async_fn)(void (*)(void *), void *),
    struct replay_bt_job *job)
{
    if (!async_fn || !job) return;
    uint32_t gen = job->gen;
    uint32_t conn_gen = job->conn_gen;
    if (async_fn(iap_replay_disable_bt_on_queue, job) != 0) {
        free(job);
        pthread_mutex_lock(&g_lock);
        if (g_ch.generation == gen && g_ch.daemon_conn_gen == conn_gen) {
            g_ch.disable_bt_scheduled = 0;
        }
        pthread_mutex_unlock(&g_lock);
        LOG_WARN(LOG_MODULE, "failed to enqueue deferred disableBluetooth on http_queue");
    }
}

static void iap_send_completion(int status, void *response, void *ctx)
{
    uint32_t conn_gen = (uint32_t)(uintptr_t)ctx;
    (void)response;
    if (status == 0) {
        int (*async_fn)(void (*)(void *), void *) = NULL;
        struct replay_bt_job *job = NULL;
        pthread_mutex_lock(&g_lock);
        if (g_ch.active && g_ch.daemon_connected && g_ch.daemon_conn_gen == conn_gen) {
            if (g_ch.tx_ok_count < UINT32_MAX) g_ch.tx_ok_count++;
            maybe_schedule_disable_bt_replay_locked(&async_fn, &job);
        }
        pthread_mutex_unlock(&g_lock);
        dispatch_disable_bt_replay(async_fn, job);
    } else {
        LOG_WARN(LOG_MODULE, "iAPSendMessage event completion err=%d%s", status, ap_status(status));
    }
}

static int write_all_fd(int fd, const uint8_t *buf, size_t len)
{
    size_t off = 0;
    uint64_t deadline = iap_monotonic_ms() + 250u;
#ifdef __QNX__
    const int send_flags = 0; /* QNX 6.5 io-pkt rejects MSG_NOSIGNAL with ENOSYS; SIGPIPE is SIG_IGN */
#else
    const int send_flags = MSG_NOSIGNAL;
#endif
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, send_flags);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n == 0) return -1;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            pthread_mutex_lock(&g_lock);
            int stopping = g_ch.stop;
            pthread_mutex_unlock(&g_lock);
            if (stopping) return -1;
            uint64_t now = iap_monotonic_ms();
            if (now >= deadline) return -1;
            int wait_ms = (int)(deadline - now);
            if (wait_ms > 50) wait_ms = 50;
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            int pr = poll(&pfd, 1, wait_ms);
            if (pr < 0 && errno == EINTR) continue;
            if (pr < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return -1;
            continue;
        }
        return -1;
    }
    return 0;
}

static int connect_daemon_loopback(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 250000;
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)CP_IAP_DAEMON_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    (void)fcntl(fd, F_SETFL, O_NONBLOCK);
    return fd;
}

/* Bind an explicit PF-allowed fixed port: AF_INET mandatory, AF_INET6 V6ONLY
 * best-effort on the same port. Never falls back to ephemeral port 0. */
static int open_listen_sockets(int *out_fd4, int *out_fd6, uint16_t *out_port)
{
    *out_fd4 = -1;
    *out_fd6 = -1;
    *out_port = 0;

    for (size_t i = 0; i < sizeof(IAP_PF_PORTS) / sizeof(IAP_PF_PORTS[0]); ++i) {
        uint16_t port = IAP_PF_PORTS[i];
        int fd4 = socket(AF_INET, SOCK_STREAM, 0);
        if (fd4 < 0) continue;
        int one = 1;
        (void)setsockopt(fd4, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in a4;
        memset(&a4, 0, sizeof(a4));
        a4.sin_family = AF_INET;
        a4.sin_addr.s_addr = htonl(INADDR_ANY);
        a4.sin_port = htons(port);
        if (bind(fd4, (struct sockaddr *)&a4, sizeof(a4)) != 0 || listen(fd4, 2) != 0) {
            close(fd4);
            continue;
        }
        (void)fcntl(fd4, F_SETFL, O_NONBLOCK);

        int fd6 = socket(AF_INET6, SOCK_STREAM, 0);
        if (fd6 >= 0) {
            int v6only = 1;
            (void)setsockopt(fd6, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
            if (setsockopt(fd6, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof(v6only)) == 0) {
                struct sockaddr_in6 a6;
                memset(&a6, 0, sizeof(a6));
                a6.sin6_family = AF_INET6;
                a6.sin6_addr = in6addr_any;
                a6.sin6_port = htons(port);
                if (bind(fd6, (struct sockaddr *)&a6, sizeof(a6)) != 0 || listen(fd6, 2) != 0) {
                    close(fd6);
                    fd6 = -1;
                } else {
                    (void)fcntl(fd6, F_SETFL, O_NONBLOCK);
                }
            } else {
                close(fd6);
                fd6 = -1;
            }
        }

        *out_fd4 = fd4;
        *out_fd6 = fd6;
        *out_port = port;
        return 0;
    }
    return -1;
}

static int send_iap_event_to_phone(void *session, uint32_t gen, const uint8_t *bytes, size_t len)
{
    if (!session || !bytes || !len || len > (size_t)INT_MAX || !icf_init()) return kParamErr;
    void *params = icf.dict_create(NULL, 0, icf.dict_kcb, icf.dict_vcb);
    void *cmd = icf.dict_create(NULL, 0, icf.dict_kcb, icf.dict_vcb);
    void *cfdata = icf.data_create(NULL, bytes, (int)len);
    void *k_data = icf.string(NULL, "data", 0x08000100);
    void *k_params = icf.string(NULL, "params", 0x08000100);
    void *k_type = icf.string(NULL, "type", 0x08000100);
    int rc = kNoMemoryErr;
    if (params && cmd && cfdata && k_data && k_params && k_type) {
        icf.dict_set(params, k_data, cfdata);
        /* Pinned MU1316 libairplay.so 0x56b2c..0x56b88: CFDictionarySetCString
         * saves arg2 (key) and passes it unchanged to CFDictionarySetValue;
         * key MUST be a valid CFStringRef (only the value is wrapped). */
        if (icf.dict_set_cstr(cmd, k_type, "iAPSendMessage", 14) == 0) {
            icf.dict_set(cmd, k_params, params);
            rc = icf.send_cmd(session, cmd, (void *)iap_send_completion, (void *)(uintptr_t)gen);
        }
    }
    if (k_type) icf.release(k_type);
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
    if (*c->daemon_fd >= 0) {
        if (write_all_fd(*c->daemon_fd, bytes, len) != 0) {
            LOG_WARN(LOG_MODULE, "daemon relay write failed errno=%d", errno);
            close(*c->daemon_fd);
            *c->daemon_fd = -1;
            pthread_mutex_lock(&g_lock);
            if (g_ch.active && g_ch.generation == c->gen) {
                g_ch.daemon_connected = 0;
                g_ch.tx_ok_count = 0;
                g_ch.rx_from_phone_count = 0;
                g_ch.disable_bt_scheduled = 0;
            }
            pthread_mutex_unlock(&g_lock);
        } else {
            int (*async_fn)(void (*)(void *), void *) = NULL;
            struct replay_bt_job *job = NULL;
            pthread_mutex_lock(&g_lock);
            if (g_ch.active && g_ch.generation == c->gen && g_ch.daemon_connected) {
                if (g_ch.rx_from_phone_count < UINT32_MAX) g_ch.rx_from_phone_count++;
                maybe_schedule_disable_bt_replay_locked(&async_fn, &job);
            }
            pthread_mutex_unlock(&g_lock);
            dispatch_disable_bt_replay(async_fn, job);
        }
    } else {
        pthread_mutex_lock(&g_lock);
        if (g_ch.active && g_ch.generation == c->gen) {
            (void)rx_ring_push_locked(bytes, len);
        }
        pthread_mutex_unlock(&g_lock);
    }
    return 0;
}

static void *iap_channel_worker(void *arg)
{
    uint32_t gen = (uint32_t)(uintptr_t)arg;
    int wake_fd;
    void *session = NULL;

    pthread_mutex_lock(&g_lock);
    if (!g_ch.active || g_ch.generation != gen) {
        pthread_mutex_unlock(&g_lock);
        return NULL;
    }
    wake_fd = g_ch.wake_pipe[0];
    session = g_ch.session ? icf.retain(g_ch.session) : NULL;
    pthread_mutex_unlock(&g_lock);

    /* Worker-owned state (never touched by other threads). */
    int listen_fd4 = -1;
    int listen_fd6 = -1;
    int client_fd = -1;
    int daemon_fd = -1;
    uint32_t conn_gen = 0;
    int have_parser = 0;
    uint8_t ds_key[32];
    memset(ds_key, 0, sizeof(ds_key));
    struct cp_iap_parser parser;
    memset(&parser, 0, sizeof(parser));
    uint8_t buf[4096];
    uint64_t last_tick_ms = 0;

    LOG_INFO(LOG_MODULE, "iAPChannel worker started gen=%u", gen);

    for (;;) {
        int stop = 0;
        int record_ready = 0;
        int clear_ds = 0;
        int adopt_ds = 0;
        int new_l4 = -1, new_l6 = -1;
        uint8_t new_key[32];
        size_t drain_len = 0;
        uint8_t drain_buf[4096];
        void (*tick_fn)(void) = NULL;

        pthread_mutex_lock(&g_lock);
        stop = g_ch.stop || !g_ch.active || g_ch.generation != gen;
        if (!stop) {
            tick_fn = g_tick_fn;
            if (g_ch.pending_ds_clear) {
                clear_ds = 1;
                g_ch.pending_ds_clear = 0;
            }
            if (g_ch.pending_ds_ready) {
                adopt_ds = 1;
                new_l4 = g_ch.pending_listen4;
                new_l6 = g_ch.pending_listen6;
                memcpy(new_key, g_ch.pending_key, 32);
                g_ch.pending_ds_ready = 0;
                g_ch.pending_listen4 = -1;
                g_ch.pending_listen6 = -1;
                erase_mem(g_ch.pending_key, sizeof(g_ch.pending_key));
            }
            if (g_ch.record_seen) {
                uint64_t elapsed = iap_monotonic_ms() - g_ch.record_at_ms;
                if (elapsed >= IAP_RECORD_SETTLE_MS || g_ch.rx_len > 0) {
                    record_ready = 1;
                }
            }
            if (daemon_fd >= 0 && g_ch.rx_len > 0) {
                drain_len = rx_ring_pop_locked(drain_buf, sizeof(drain_buf));
            }
        }
        pthread_mutex_unlock(&g_lock);
        if (stop) break;

        if (tick_fn) {
            uint64_t now_ms = iap_monotonic_ms();
            if (!last_tick_ms || now_ms < last_tick_ms || now_ms - last_tick_ms >= 1000u) {
                last_tick_ms = now_ms;
                tick_fn();
            }
        }

        if (clear_ds) {
            close_fd(&client_fd);
            close_fd(&listen_fd4);
            close_fd(&listen_fd6);
            if (have_parser) { cp_iap_parser_free(&parser); have_parser = 0; }
            erase_mem(ds_key, sizeof(ds_key));
            LOG_INFO(LOG_MODULE, "iAPChannel scoped type-130 DataStream cleared (relay kept alive) gen=%u", gen);
        }

        if (adopt_ds) {
            close_fd(&client_fd);
            close_fd(&listen_fd4);
            close_fd(&listen_fd6);
            if (have_parser) cp_iap_parser_free(&parser);
            memcpy(ds_key, new_key, 32);
            erase_mem(new_key, sizeof(new_key));
            cp_iap_parser_init(&parser, ds_key, cp_pair_open);
            have_parser = 1;
            listen_fd4 = new_l4;
            listen_fd6 = new_l6;
            LOG_INFO(LOG_MODULE, "iAPChannel worker adopted DataStream 130 listeners fd4=%d fd6=%d gen=%u",
                     listen_fd4, listen_fd6, gen);
        }

        /* Drain queued phone->daemon iAPSendMessage bytes WITHOUT holding g_lock. */
        if (drain_len > 0 && daemon_fd >= 0) {
            if (write_all_fd(daemon_fd, drain_buf, drain_len) != 0) {
                LOG_WARN(LOG_MODULE, "iAPChannel daemon write failed errno=%d gen=%u", errno, gen);
                close_fd(&daemon_fd);
                pthread_mutex_lock(&g_lock);
                if (g_ch.active && g_ch.generation == gen) {
                    g_ch.daemon_connected = 0;
                    g_ch.tx_ok_count = 0;
                    g_ch.rx_from_phone_count = 0;
                    g_ch.disable_bt_scheduled = 0;
                }
                pthread_mutex_unlock(&g_lock);
            } else {
                int (*async_fn)(void (*)(void *), void *) = NULL;
                struct replay_bt_job *job = NULL;
                pthread_mutex_lock(&g_lock);
                if (g_ch.active && g_ch.generation == gen && g_ch.daemon_connected) {
                    if (g_ch.rx_from_phone_count < UINT32_MAX) g_ch.rx_from_phone_count++;
                    maybe_schedule_disable_bt_replay_locked(&async_fn, &job);
                }
                pthread_mutex_unlock(&g_lock);
                dispatch_disable_bt_replay(async_fn, job);
                /* Keep draining immediately if ring still has more data. */
                continue;
            }
        }

        /* Connect loopback relay to wireless-daemon ONLY once RECORD has settled
         * (matching LIVI cpStack.ts:461-474: never emit iAP2 marker before RECORD). */
        if (daemon_fd < 0 && record_ready) {
            int dfd = connect_daemon_loopback();
            if (dfd >= 0) {
                daemon_fd = dfd;
                pthread_mutex_lock(&g_lock);
                if (g_ch.active && g_ch.generation == gen) {
                    g_ch.daemon_conn_gen++;
                    if (g_ch.daemon_conn_gen == 0) g_ch.daemon_conn_gen = 1;
                    conn_gen = g_ch.daemon_conn_gen;
                    g_ch.daemon_connected = 1;
                    /* Reset readiness counters per daemon connection so a new
                     * tunnel never inherits stale proof from a dead one. */
                    g_ch.tx_ok_count = 0;
                    g_ch.rx_from_phone_count = 0;
                    g_ch.disable_bt_scheduled = 0;
                }
                pthread_mutex_unlock(&g_lock);
                LOG_INFO(LOG_MODULE, "iAPChannel connected to wireless-daemon 127.0.0.1:%u gen=%u conn=%u",
                         CP_IAP_DAEMON_PORT, gen, conn_gen);
                /* Loop back immediately to flush any queued rx_ring bytes. */
                continue;
            }
        }

        struct pollfd pfds[5];
        nfds_t nfds = 0;
        int idx_wake = -1, idx_l4 = -1, idx_l6 = -1, idx_client = -1, idx_daemon = -1;

        idx_wake = (int)nfds;
        pfds[nfds].fd = wake_fd; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++;

        if (listen_fd4 >= 0 && client_fd < 0) {
            idx_l4 = (int)nfds;
            pfds[nfds].fd = listen_fd4; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++;
        }
        if (listen_fd6 >= 0 && client_fd < 0) {
            idx_l6 = (int)nfds;
            pfds[nfds].fd = listen_fd6; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++;
        }
        if (client_fd >= 0) {
            idx_client = (int)nfds;
            pfds[nfds].fd = client_fd; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++;
        }
        if (daemon_fd >= 0) {
            idx_daemon = (int)nfds;
            pfds[nfds].fd = daemon_fd; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++;
        }

        int timeout_ms = (daemon_fd < 0) ? 100 : 1000;
        /* The proof usually completes during the hold, with nothing left to trigger the replay. */
        int (*hold_fn)(void (*)(void *), void *) = NULL;
        struct replay_bt_job *hold_job = NULL;
        pthread_mutex_lock(&g_lock);
        if (g_ch.active && g_ch.generation == gen && g_ch.pending_disable_bt &&
            !g_ch.disable_bt_scheduled) {
            uint32_t left = disable_bt_hold_left_locked();
            if (left == 0) maybe_schedule_disable_bt_replay_locked(&hold_fn, &hold_job);
            else if (left < (uint32_t)timeout_ms) timeout_ms = (int)left;
        }
        pthread_mutex_unlock(&g_lock);
        dispatch_disable_bt_replay(hold_fn, hold_job);
        int pr = poll(pfds, nfds, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;

        if (idx_wake >= 0 && (pfds[idx_wake].revents & (POLLIN | POLLHUP | POLLERR))) {
            uint8_t drain[32];
            ssize_t r = read(wake_fd, drain, sizeof(drain));
            (void)r;
        }

        int accept_fd = -1;
        if (idx_l4 >= 0 && (pfds[idx_l4].revents & POLLIN)) accept_fd = listen_fd4;
        else if (idx_l6 >= 0 && (pfds[idx_l6].revents & POLLIN)) accept_fd = listen_fd6;
        if (accept_fd >= 0 && client_fd < 0) {
            int cfd = accept(accept_fd, NULL, NULL);
            if (cfd >= 0) {
                int one = 1;
                (void)setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                (void)fcntl(cfd, F_SETFL, O_NONBLOCK);
                client_fd = cfd;
                if (have_parser) {
                    cp_iap_parser_free(&parser);
                    cp_iap_parser_init(&parser, ds_key, cp_pair_open);
                }
                LOG_INFO(LOG_MODULE, "iAPChannel DataStream 130 phone connected gen=%u fd=%d via=%s",
                         gen, cfd, accept_fd == listen_fd4 ? "ipv4" : "ipv6");
            }
        }

        if (idx_client >= 0 && (pfds[idx_client].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = recv(client_fd, buf, sizeof(buf), 0);
            if (n <= 0) {
                if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
                LOG_INFO(LOG_MODULE, "iAPChannel DataStream 130 closed gen=%u n=%zd (keeping iAPSendMessage relay alive)",
                         gen, n);
                /* One-shot per SETUP seed: never reuse ds_key from nonce 0 after close. */
                close_fd(&client_fd);
                close_fd(&listen_fd4);
                close_fd(&listen_fd6);
                if (have_parser) { cp_iap_parser_free(&parser); have_parser = 0; }
                erase_mem(ds_key, sizeof(ds_key));
                /* Do NOT break: keep worker + daemon_fd + iAPSendMessage relay alive! */
            } else if (have_parser) {
                struct worker_deliver_ctx dctx = { &daemon_fd, gen };
                if (cp_iap_parser_feed(&parser, buf, (size_t)n, worker_deliver_to_daemon, &dctx) != 0) {
                    LOG_WARN(LOG_MODULE, "iAPChannel DataStream 130 decrypt/parse failed gen=%u (closing stream only)", gen);
                    close_fd(&client_fd);
                    close_fd(&listen_fd4);
                    close_fd(&listen_fd6);
                    cp_iap_parser_free(&parser);
                    have_parser = 0;
                    erase_mem(ds_key, sizeof(ds_key));
                }
            }
        }

        if (idx_daemon >= 0 && (pfds[idx_daemon].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = recv(daemon_fd, buf, sizeof(buf), 0);
            if (n <= 0) {
                if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
                LOG_WARN(LOG_MODULE, "iAPChannel daemon relay closed gen=%u n=%zd", gen, n);
                close_fd(&daemon_fd);
                pthread_mutex_lock(&g_lock);
                if (g_ch.active && g_ch.generation == gen) {
                    g_ch.daemon_connected = 0;
                    g_ch.tx_ok_count = 0;
                    g_ch.rx_from_phone_count = 0;
                    g_ch.disable_bt_scheduled = 0;
                }
                pthread_mutex_unlock(&g_lock);
                continue;
            }
            int rc = send_iap_event_to_phone(session, conn_gen, buf, (size_t)n);
            if (rc != 0) {
                LOG_WARN(LOG_MODULE, "iAPChannel iAPSendMessage send failed rc=%d%s len=%zd",
                         rc, ap_status(rc), n);
            }
        }
    }

    if (have_parser) cp_iap_parser_free(&parser);
    erase_mem(ds_key, sizeof(ds_key));
    close_fd(&client_fd);
    close_fd(&listen_fd4);
    close_fd(&listen_fd6);
    close_fd(&daemon_fd);
    pthread_mutex_lock(&g_lock);
    if (g_ch.generation == gen) {
        g_ch.active = 0;
        g_ch.daemon_connected = 0;
        g_ch.tx_ok_count = 0;
        g_ch.rx_from_phone_count = 0;
        g_ch.disable_bt_scheduled = 0;
    }
    pthread_mutex_unlock(&g_lock);
    if (session) icf.release(session);
    LOG_INFO(LOG_MODULE, "iAPChannel worker exited gen=%u", gen);
    return NULL;
}

/* Caller MUST hold g_lifecycle_lock AND g_lock. Returns holding both. */
static void stop_worker_locked_and_join(void)
{
    int had_thread = g_ch.thread_created;
    pthread_t th = g_ch.thread;
    g_ch.thread_created = 0;
    g_ch.stop = 1;
    g_ch.active = 0;
    g_ch.daemon_connected = 0;
    g_ch.tx_ok_count = 0;
    g_ch.rx_from_phone_count = 0;
    g_ch.disable_bt_scheduled = 0;
    wake_worker_locked();
    pthread_mutex_unlock(&g_lock);

    if (had_thread) pthread_join(th, NULL);

    pthread_mutex_lock(&g_lock);
    close_fd(&g_ch.pending_listen4);
    close_fd(&g_ch.pending_listen6);
    g_ch.pending_ds_ready = 0;
    g_ch.pending_ds_clear = 0;
    erase_mem(g_ch.pending_key, sizeof(g_ch.pending_key));
    close_fd(&g_ch.wake_pipe[0]);
    close_fd(&g_ch.wake_pipe[1]);
    void *old = g_ch.session;
    void *old_qual = g_ch.disable_bt_qual;
    void *old_params = g_ch.disable_bt_params;
    g_ch.session = NULL;
    g_ch.pending_disable_bt = 0;
    g_ch.disable_bt_scheduled = 0;
    g_ch.disable_bt_flags = 0;
    g_ch.disable_bt_qual = NULL;
    g_ch.disable_bt_params = NULL;
    g_ch.record_seen = 0;
    g_ch.record_at_ms = 0;
    g_ch.rx_head = 0;
    g_ch.rx_len = 0;
    g_ch.rx_dropped = 0;
    g_ch.stop = 0;
    if (old || old_qual || old_params) {
        pthread_mutex_unlock(&g_lock);
        if (old_qual) icf.release(old_qual);
        if (old_params) icf.release(old_params);
        if (old) icf.release(old);
        pthread_mutex_lock(&g_lock);
    }
}

/* Caller MUST hold g_lifecycle_lock AND g_lock. Returns holding both. */
static int ensure_worker_started_locked(void *session)
{
    if (g_ch.active && g_ch.thread_created && g_ch.session == session) return 0;
    if (g_ch.thread_created || g_ch.active) {
        stop_worker_locked_and_join();
    }
    int wpipe[2] = { -1, -1 };
    if (pipe(wpipe) != 0) return -1;
    (void)fcntl(wpipe[0], F_SETFL, O_NONBLOCK);
    (void)fcntl(wpipe[1], F_SETFL, O_NONBLOCK);

    g_ch.generation++;
    if (g_ch.generation == 0) g_ch.generation = 1;
    uint32_t gen = g_ch.generation;
    g_ch.active = 1;
    g_ch.stop = 0;
    g_ch.session = icf.retain(session);
    g_ch.record_seen = 0;
    g_ch.record_at_ms = 0;
    g_ch.daemon_connected = 0;
    g_ch.tx_ok_count = 0;
    g_ch.rx_from_phone_count = 0;
    g_ch.disable_bt_scheduled = 0;
    g_ch.pending_ds_ready = 0;
    g_ch.pending_ds_clear = 0;
    g_ch.pending_listen4 = -1;
    g_ch.pending_listen6 = -1;
    g_ch.rx_head = 0;
    g_ch.rx_len = 0;
    g_ch.rx_dropped = 0;
    g_ch.wake_pipe[0] = wpipe[0];
    g_ch.wake_pipe[1] = wpipe[1];

    int terr = pthread_create(&g_ch.thread, NULL, iap_channel_worker, (void *)(uintptr_t)gen);
    if (terr != 0) {
        g_ch.active = 0;
        close_fd(&g_ch.wake_pipe[0]);
        close_fd(&g_ch.wake_pipe[1]);
        void *old = g_ch.session;
        g_ch.session = NULL;
        pthread_mutex_unlock(&g_lock);
        if (old) icf.release(old);
        pthread_mutex_lock(&g_lock);
        LOG_ERROR(LOG_MODULE, "iAPChannel worker pthread_create failed err=%d", terr);
        return -1;
    }
    g_ch.thread_created = 1;
    return 0;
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

void cp_iap_channel_on_record(void *session)
{
    if (!session || !cp_dio_owner_is_wireless()) return;
    pthread_mutex_lock(&g_lock);
    if (g_ch.active && g_ch.session == session && !g_ch.record_seen) {
        g_ch.record_seen = 1;
        g_ch.record_at_ms = iap_monotonic_ms();
        wake_worker_locked();
        LOG_INFO(LOG_MODULE, "iAPChannel RECORD observed session=%p gen=%u", session, g_ch.generation);
    }
    pthread_mutex_unlock(&g_lock);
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
        int feature_merged = 0;
        if (k_enab) {
            const void *existing = icf.dict_get(setup->response, k_enab);
            if (array_contains_str(existing, "iAPChannel")) {
                feature_merged = 1;
            } else {
                void *merged = icf.arr_create(NULL, 0, icf.arr_cb);
                void *tok = icf.string(NULL, "iAPChannel", 0x08000100);
                if (merged && tok) {
                    if (existing && icf.type(existing) == icf.array_type()) {
                        long n = icf.arr_count(existing);
                        for (long i = 0; i < n; ++i) icf.arr_append(merged, icf.arr_at(existing, i));
                    }
                    icf.arr_append(merged, tok);
                    icf.dict_set(setup->response, k_enab, merged);
                    feature_merged = 1;
                }
                if (tok) icf.release(tok);
                if (merged) icf.release(merged);
            }
            icf.release(k_enab);
        }
        if (feature_merged) {
            pthread_mutex_lock(&g_lifecycle_lock);
            pthread_mutex_lock(&g_lock);
            if (ensure_worker_started_locked(setup->session) == 0) {
                g_negotiated_session = setup->session;
                LOG_INFO(LOG_MODULE, "control SETUP: enabledFeatures += iAPChannel session=%p gen=%u",
                         setup->session, g_ch.generation);
            }
            pthread_mutex_unlock(&g_lock);
            pthread_mutex_unlock(&g_lifecycle_lock);
        }
    }

    /* 2. Stream SETUP type 130: attach PF-allowed fixed-port DataStream listener. */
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

    int lfd4 = -1, lfd6 = -1;
    uint16_t port = 0;
    if (open_listen_sockets(&lfd4, &lfd6, &port) != 0) {
        erase_mem(key, sizeof(key));
        pthread_mutex_lock(&g_lock);
        if (g_negotiated_session == setup->session) g_negotiated_session = NULL;
        pthread_mutex_unlock(&g_lock);
        LOG_ERROR(LOG_MODULE, "iAPChannel PF-allowed ports (6200/6100/5010) busy; skipping type 130");
        return;
    }

    /* Build & populate { type: 130, streamID: 1, dataPort: port } BEFORE
     * publishing the bound listener and key to g_ch, so OOM cannot leave an
     * orphaned fixed-port listener queued on the worker. */
    void *k_streams = icf.string(NULL, "streams", 0x08000100);
    void *entry = icf.dict_create(NULL, 0, icf.dict_kcb, icf.dict_vcb);
    void *k_type = icf.string(NULL, "type", 0x08000100);
    void *k_sid  = icf.string(NULL, "streamID", 0x08000100);
    void *k_port = icf.string(NULL, "dataPort", 0x08000100);
    int entry_err = (!k_streams || !entry || !k_type || !k_sid || !k_port ||
                     icf.dict_set_i64(entry, k_type, CP_IAP_STREAM_TYPE) != 0 ||
                     icf.dict_set_i64(entry, k_sid, 1) != 0 ||
                     icf.dict_set_i64(entry, k_port, (int64_t)port) != 0);
    if (k_type) icf.release(k_type);
    if (k_sid)  icf.release(k_sid);
    if (k_port) icf.release(k_port);
    void *streams = (!entry_err) ? icf.dict_get(setup->response, k_streams) : NULL;
    int need_arr = (!entry_err) && !(streams && icf.type(streams) == icf.array_type());
    void *new_arr = need_arr ? icf.arr_create(NULL, 0, icf.arr_cb) : NULL;
    if (entry_err || (need_arr && !new_arr)) {
        if (new_arr) icf.release(new_arr);
        if (entry) icf.release(entry);
        if (k_streams) icf.release(k_streams);
        close_fd(&lfd4);
        close_fd(&lfd6);
        erase_mem(key, sizeof(key));
        setup->result = kNoMemoryErr;
        return;
    }

    uint32_t gen = 0;
    pthread_mutex_lock(&g_lifecycle_lock);
    pthread_mutex_lock(&g_lock);
    if (ensure_worker_started_locked(setup->session) != 0) {
        if (g_negotiated_session == setup->session) g_negotiated_session = NULL;
        pthread_mutex_unlock(&g_lock);
        pthread_mutex_unlock(&g_lifecycle_lock);
        if (new_arr) icf.release(new_arr);
        icf.release(entry);
        icf.release(k_streams);
        close_fd(&lfd4);
        close_fd(&lfd6);
        erase_mem(key, sizeof(key));
        return;
    }
    close_fd(&g_ch.pending_listen4);
    close_fd(&g_ch.pending_listen6);
    g_ch.pending_ds_clear = 0;
    g_ch.pending_listen4 = lfd4;
    g_ch.pending_listen6 = lfd6;
    memcpy(g_ch.pending_key, key, 32);
    erase_mem(key, sizeof(key));
    g_ch.pending_ds_ready = 1;
    gen = g_ch.generation;
    wake_worker_locked();
    pthread_mutex_unlock(&g_lock);
    pthread_mutex_unlock(&g_lifecycle_lock);

    if (new_arr) {
        icf.arr_append(new_arr, entry);
        icf.dict_set(setup->response, k_streams, new_arr);
        icf.release(new_arr);
    } else {
        icf.arr_append(streams, entry);
    }
    icf.release(entry);
    icf.release(k_streams);
    (void)seed;
    (void)gen;
    LOG_INFO(LOG_MODULE, "SETUP iAPChannel (type 130) ready dataPort=%u seed=%llu gen=%u",
             (unsigned)port, (unsigned long long)seed, gen);
}

void cp_iap_channel_on_control(hook_control_ctx_t *control)
{
    if (!control || !control->command || !cp_dio_owner_is_wireless() || !icf_init()) return;
    char cmd[64];
    if (!icf.str_cstr(control->command, cmd, (int)sizeof(cmd), 0x08000100)) return;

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

        /* Enqueue into worker ring buffer ONLY — never call send()/close() here!
         * rx_from_phone_count is incremented by worker ONLY after daemon write succeeds. */
        pthread_mutex_lock(&g_lock);
        if (g_ch.active && g_ch.session == control->session) {
            if (rx_ring_push_locked(bytes, (size_t)n) == 0) {
                wake_worker_locked();
            }
        }
        pthread_mutex_unlock(&g_lock);
        return;
    }

    if (strcmp(cmd, "disableBluetooth") == 0) {
        int ready = 0;
        int active = 0, dconn = 0;
        uint32_t tx_ok = 0, rx_cnt = 0, hold = 0;
        void *new_qual = control->qualifier ? icf.retain(control->qualifier) : NULL;
        void *new_params = control->params ? icf.retain(control->params) : NULL;
        void *drop_qual = NULL, *drop_params = NULL;

        pthread_mutex_lock(&g_lock);
        active = (g_ch.active && control->session != NULL && g_ch.session == control->session);
        dconn = g_ch.daemon_connected;
        tx_ok = g_ch.tx_ok_count;
        rx_cnt = g_ch.rx_from_phone_count;
        hold = active ? disable_bt_hold_left_locked() : 0;
        ready = active && dconn && tx_ok > 0 && rx_cnt > 0 && hold == 0;
        if (!ready && active) {
            drop_qual = g_ch.disable_bt_qual;
            drop_params = g_ch.disable_bt_params;
            g_ch.pending_disable_bt = 1;
            g_ch.disable_bt_scheduled = 0;
            g_ch.disable_bt_flags = control->flags;
            g_ch.disable_bt_qual = new_qual;
            g_ch.disable_bt_params = new_params;
            new_qual = NULL;
            new_params = NULL;
        } else if (ready && g_ch.pending_disable_bt) {
            /* Direct disableBluetooth is being allowed right now on http_queue;
             * clear any older deferred copy so a queued async replay does not duplicate it. */
            drop_qual = g_ch.disable_bt_qual;
            drop_params = g_ch.disable_bt_params;
            g_ch.pending_disable_bt = 0;
            g_ch.disable_bt_scheduled = 0;
            g_ch.disable_bt_flags = 0;
            g_ch.disable_bt_qual = NULL;
            g_ch.disable_bt_params = NULL;
        }
        pthread_mutex_unlock(&g_lock);

        if (drop_qual) icf.release(drop_qual);
        if (drop_params) icf.release(drop_params);
        if (new_qual) icf.release(new_qual);
        if (new_params) icf.release(new_params);

        if (!ready) {
            LOG_WARN(LOG_MODULE,
                     "%s disableBluetooth (active=%d daemon=%d tx=%u rx=%u hold=%ums; keeping BT RFCOMM)",
                     active ? "deferring" : "suppressing",
                     active, dconn, tx_ok, rx_cnt, hold);
            control->handled = 1;
            control->result = 0;
        } else {
            LOG_WARN(LOG_MODULE,
                     "allowing disableBluetooth (iAPChannel proven over Wi-Fi daemon=1 tx=%u rx=%u)",
                     tx_ok, rx_cnt);
        }
    }
}

void cp_iap_channel_teardown(void *session, void *request)
{
    int full_teardown = (request == NULL);
    int scoped_130 = 0;
    if (!full_teardown && request && icf_init()) {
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
                    scoped_130 = 1;
                    break;
                }
            }
            if (k_type) icf.release(k_type);
        }
    }
    if (!full_teardown && !scoped_130) return;

    if (scoped_130) {
        /* Scoped type-130 TEARDOWN: clear DataStream listener/client/key ONLY;
         * preserve the session-wide worker, RECORD state, and iAPSendMessage relay
         * (matching LIVI cpStack.ts:405-436). */
        pthread_mutex_lock(&g_lock);
        if (!session || g_staged_session == session) {
            g_staged = 0;
            g_staged_session = NULL;
            erase_mem(g_staged_key, sizeof(g_staged_key));
            g_staged_seed = 0;
        }
        if (g_ch.active && (!session || g_ch.session == session)) {
            close_fd(&g_ch.pending_listen4);
            close_fd(&g_ch.pending_listen6);
            g_ch.pending_ds_ready = 0;
            erase_mem(g_ch.pending_key, sizeof(g_ch.pending_key));
            g_ch.pending_ds_clear = 1;
            wake_worker_locked();
        }
        pthread_mutex_unlock(&g_lock);
        return;
    }

    pthread_mutex_lock(&g_lifecycle_lock);
    pthread_mutex_lock(&g_lock);
    if (!session || g_negotiated_session == session) {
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
    pthread_mutex_unlock(&g_lifecycle_lock);
}

void cp_iap_channel_shutdown(void)
{
    cp_iap_channel_teardown(NULL, NULL);
}

void cp_iap_channel_set_tick_fn(void (*fn)(void))
{
    pthread_mutex_lock(&g_lock);
    g_tick_fn = fn;
    pthread_mutex_unlock(&g_lock);
}

void cp_iap_channel_set_async_http_fn(int (*fn)(void (*)(void *), void *))
{
    pthread_mutex_lock(&g_lock);
    g_async_http_fn = fn;
    pthread_mutex_unlock(&g_lock);
}

#endif /* !CP_IAP_CHANNEL_PARSER_ONLY */
