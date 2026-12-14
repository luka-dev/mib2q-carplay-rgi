/* MHI2Q pre-reboot install preparation helper using native COMM V5 / DSI IPC.
 *
 * Connects to /dev/eso/broker as an ephemeral dynamic COMM agent and executes
 * requested steps before clean IOC soft reboot:
 *   - DSIBluetooth.requestRestoreFactorySettings (clear bonded BT devices)
 *   - DSIWLAN.setRole(AP=1) + DSIWLAN.setRFActive(true) + ensure sSIDBroadcast=true
 *     via updateProfile/setProfile (bring up visible uap0 hotspot for Wireless CarPlay)
 *   - DSIPersistence.flushSQLDatabase (flush RAM persistence to persistence.sqlite)
 *
 * Method IDs, UUIDs, and interface keys verified against MU1316/MU1329/MU1003/MU1404
 * LSD bytecode, dsi.networking.ems_table.json, and connectionmanager.
 * Zero external dependencies beyond libc/libsocket.
 */
#define _POSIX_C_SOURCE 200809L
#ifdef __QNXNTO__
#define _QNX_SOURCE 1
#else
#define _DEFAULT_SOURCE 1
#endif

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define COMM_V5 5U
#define MAX_PACKET 8192U

#define MSG_INIT           0
#define MSG_ANNOUNCE_FEAT  1
#define MSG_SET_FEATURE    2
#define MSG_CREATE_STUB    3
#define MSG_STUB_CREATED   4
#define MSG_DESTROY_STUB   5
#define MSG_CALL_METHOD    6
#define MSG_PROXY_ALIVE    7
#define MSG_EXIT           8
#define MSG_BROKER_ACK     9
#define MSG_DROP           10
#define MSG_CREATE_RRSTUB  12
#define MSG_RRSTUB_CREATED 13
#define MSG_PING           14

#define BROKER_AGENT_ID      100
#define PERSISTENCE_AGENT_ID 104
#define BLUETOOTH_AGENT_ID   312
#define CONMAN_AGENT_ID      316

#define BROKER_M_ANNOUNCE         0
#define BROKER_M_LOOKUP_SERVICE   1
#define BROKER_M_REGISTER_SERVICE 2
#define BROKER_M_UNREGISTER       3
#define AGENT_M_SERVICE_UPDATE    2

/* Canonical MU1316 UUIDs (raw 16-byte big-endian string order) */
static const char UUID_BROKER[]     = "8d4f7cec-be0c-49b7-b1b6-1e3e4c26b847";
static const char KEY_BROKER[]      = "8935d19b-313a-5d23-bf1f-64bc869ad5a7";
static const char UUID_AGENT[]      = "78a07e56-255a-4309-8bde-b1e1c73bc71c";
static const char KEY_AGENT[]       = "299585a3-5e89-5854-a716-dafd54af2e50";

static const char UUID_PERS_REQ[]   = "e0f8829c-7990-5dd2-b13d-5d15671ccd6b";
static const char KEY_PERS_REQ[]    = "c1e23993-ffb9-5051-a603-07b199fdd2d4";
static const char UUID_PERS_REP[]   = "41cba447-eba6-5c69-b37a-27fd8427a88a";
static const char KEY_PERS_REP[]    = "b20e710c-fdb9-55ad-a946-afba7a636c2a";

static const char UUID_WLAN_REQ[]   = "cb957d6d-4fc4-57ce-9169-f70096df25aa";
static const char KEY_WLAN_REQ[]    = "99c7079e-21cf-55ef-9908-8802a5f2a7d7";
static const char UUID_WLAN_REP[]   = "15f2fca3-02cf-5877-9cdc-5e1b1d2c45ee";
static const char KEY_WLAN_REP[]    = "cb229820-4319-510c-aa41-f4274d5a45c4";

static const char UUID_BT_REQ[]     = "7019ab65-bfac-5d07-8e83-e9a702af571a";
static const char KEY_BT_REQ[]      = "e2aca40d-27c7-587e-9f0f-b45af3f673c3";
static const char UUID_BT_REP[]     = "34b09f77-0209-59b5-b249-c330b33effb4";
static const char KEY_BT_REP[]      = "ad7487e6-9b49-5fc8-9838-2ae2d9bc0388";

#define PERS_M_FLUSH_SQL       7
#define PERS_R_ASYNC_EXC       32
#define PERS_R_FLUSH_SQL       35

#define WLAN_M_CLEAR_NOTIF_ARR 4
#define WLAN_M_SET_NOTIF_ARR   13
#define WLAN_M_SET_PROFILE     16
#define WLAN_M_SET_RF_ACTIVE   17
#define WLAN_M_SET_ROLE        19
#define WLAN_R_ASYNC_EXC       2
#define WLAN_R_SET_PROFILE     52
#define WLAN_R_SET_RF_ACTIVE   53
#define WLAN_R_SET_ROLE        54
#define WLAN_R_UPDATE_PROFILE  57
#define WLAN_ATTR_PROFILE      22
#define WLAN_ROLE_AP           1
#define DSI_ATTR_VALID         1

#define BT_M_RESTORE_FACTORY   17
#define BT_R_ASYNC_EXC         2
#define BT_R_RESTORE_FACTORY   31

typedef struct {
    uint8_t uuid[16];
    uint32_t handle;
    uint8_t key[16];
} service_id;

typedef struct {
    uint8_t buf[MAX_PACKET];
    size_t len;
    int be;
} wbuf;

typedef struct {
    const uint8_t *buf;
    size_t len;
    size_t pos;
    int be;
} rbuf;

static uint64_t now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int parse_uuid(const char *s, uint8_t out[16])
{
    int idx = 0;
    for (size_t i = 0; s[i]; ++i) {
        if (s[i] == '-') continue;
        int hi = hex_nibble(s[i]);
        int lo = s[i + 1] ? hex_nibble(s[i + 1]) : -1;
        if (hi < 0 || lo < 0 || idx >= 16) return -1;
        out[idx++] = (uint8_t)((hi << 4) | lo);
        ++i;
    }
    return idx == 16 ? 0 : -1;
}

static int make_service_id(const char *uuid_s, uint32_t handle, const char *key_s, service_id *out)
{
    if (parse_uuid(uuid_s, out->uuid) != 0) return -1;
    out->handle = handle;
    if (key_s) return parse_uuid(key_s, out->key);
    memset(out->key, 0, sizeof(out->key));
    return 0;
}

static void w_init(wbuf *w, int be, uint8_t msg_type)
{
    w->len = 1;
    w->be = be;
    w->buf[0] = msg_type;
}

static void w_raw(wbuf *w, const void *p, size_t n)
{
    if (w->len + n > MAX_PACKET) return;
    memcpy(w->buf + w->len, p, n);
    w->len += n;
}

static void w_u8(wbuf *w, uint8_t v) { w_raw(w, &v, 1); }
static void w_bool(wbuf *w, int v) { w_u8(w, v ? 0xFF : 0x00); }

static void w_u16(wbuf *w, uint16_t v)
{
    uint8_t b[2];
    if (w->be) { b[0] = (uint8_t)(v >> 8); b[1] = (uint8_t)v; }
    else       { b[0] = (uint8_t)v;        b[1] = (uint8_t)(v >> 8); }
    w_raw(w, b, 2);
}

static void w_i16(wbuf *w, int16_t v) { w_u16(w, (uint16_t)v); }

static void w_u32(wbuf *w, uint32_t v)
{
    uint8_t b[4];
    if (w->be) {
        b[0] = (uint8_t)(v >> 24); b[1] = (uint8_t)(v >> 16);
        b[2] = (uint8_t)(v >> 8);  b[3] = (uint8_t)v;
    } else {
        b[0] = (uint8_t)v;         b[1] = (uint8_t)(v >> 8);
        b[2] = (uint8_t)(v >> 16); b[3] = (uint8_t)(v >> 24);
    }
    w_raw(w, b, 4);
}

static void w_i32(wbuf *w, int32_t v) { w_u32(w, (uint32_t)v); }

static void w_proto_instance(wbuf *w, const service_id *id, int with_key)
{
    w_raw(w, id->uuid, 16);
    w_u32(w, id->handle);
    if (with_key) w_raw(w, id->key, 16);
}

static void w_opt_blob(wbuf *w, const uint8_t *data, size_t n)
{
    w_bool(w, 0);
    w_bool(w, 0);
    w_i32(w, (int32_t)n);
    w_raw(w, data, n);
}

static void w_opt_idl_instance(wbuf *w, const service_id *id)
{
    if (!id) { w_bool(w, 1); return; }
    w_bool(w, 0);
    w_opt_blob(w, id->uuid, 16);
    w_u32(w, id->handle);
    w_opt_blob(w, id->key, 16);
}

static void r_init(rbuf *r, const uint8_t *buf, size_t len, int be)
{
    r->buf = buf; r->len = len; r->pos = 0; r->be = be;
}

static int r_take(rbuf *r, uint8_t *out, size_t n)
{
    if (r->len - r->pos < n) return -1;
    memcpy(out, r->buf + r->pos, n);
    r->pos += n;
    return 0;
}

static int r_u8(rbuf *r, uint8_t *v) { return r_take(r, v, 1); }

static int r_bool(rbuf *r, int *v)
{
    uint8_t b = 0;
    if (r_u8(r, &b) != 0) return -1;
    *v = (b != 0);
    return 0;
}

static int r_u16(rbuf *r, uint16_t *v)
{
    uint8_t b[2];
    if (r_take(r, b, 2) != 0) return -1;
    *v = r->be ? (uint16_t)((b[0] << 8) | b[1]) : (uint16_t)(b[0] | (b[1] << 8));
    return 0;
}

static int r_i16(rbuf *r, int16_t *v)
{
    uint16_t u = 0;
    if (r_u16(r, &u) != 0) return -1;
    *v = (int16_t)u;
    return 0;
}

static int r_u32(rbuf *r, uint32_t *v)
{
    uint8_t b[4];
    if (r_take(r, b, 4) != 0) return -1;
    *v = r->be
        ? ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3]
        : (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
    return 0;
}

static int r_i32(rbuf *r, int32_t *v)
{
    uint32_t u = 0;
    if (r_u32(r, &u) != 0) return -1;
    *v = (int32_t)u;
    return 0;
}

static int r_string(rbuf *r, char *out, size_t cap)
{
    uint8_t enc = 0;
    int16_t slen = 0;
    if (r_u8(r, &enc) != 0 || r_i16(r, &slen) != 0 || slen < 0) return -1;
    (void)enc;
    if (r->len - r->pos < (size_t)slen) return -1;
    size_t copy = (size_t)slen < cap - 1 ? (size_t)slen : cap - 1;
    if (copy > 0) memcpy(out, r->buf + r->pos, copy);
    out[copy] = '\0';
    r->pos += (size_t)slen;
    return 0;
}

static int r_opt_string(rbuf *r, char *out, size_t cap)
{
    uint8_t is_null = 0;
    if (r_u8(r, &is_null) != 0) return -1;
    if (is_null) { if (cap) out[0] = '\0'; return 0; }
    return r_string(r, out, cap);
}

/* Wire format from fw_util_serializer DefaultExtendedDeserializer + StringEncodings:
 *   OptionalFlag (u8: 0 = present, nonzero = null)
 *   encoding (u8: 0=UTF-8 width 1, 1=UTF-16 width 2, 2=UTF-32 width 4)
 *   count (u16: 0..32767 code units), followed by count * width raw bytes.
 */
static int r_skip_opt_string(rbuf *r)
{
    uint8_t is_null = 0;
    if (r_u8(r, &is_null) != 0) return -1;
    if (is_null) return 0;
    uint8_t enc = 0;
    uint16_t count = 0;
    if (r_u8(r, &enc) != 0 || r_u16(r, &count) != 0) return -1;
    if (enc > 2U || count > 32767U) return -1;
    size_t width = (enc == 0U) ? 1U : (enc == 1U) ? 2U : 4U;
    size_t nbytes = (size_t)count * width;
    if (r->len - r->pos < nbytes) return -1;
    r->pos += nbytes;
    return 0;
}

static int r_skip_opt_string_var_array(rbuf *r)
{
    uint8_t is_null = 0;
    if (r_u8(r, &is_null) != 0) return -1;
    if (is_null) return 0;
    int32_t count = 0;
    if (r_i32(r, &count) != 0 || count < 0 || count > 64) return -1;
    for (int32_t i = 0; i < count; ++i) {
        if (r_skip_opt_string(r) != 0) return -1;
    }
    return 0;
}

typedef struct {
    int is_null;
    int valid_flag;
    int ssid_broadcast;
    size_t bcast_off;
    size_t profile_len;
} wlan_profile_view;

/* Parses DSIWLANReply.updateProfile(Profile, int validFlag) wire payload
 * matching ProfileSerializer.getOptionalProfile + trailing i32 validFlag.
 * Keeps the raw OptionalProfile slice intact so flipping only sSIDBroadcast
 * preserves every other field (including non-ASCII SSIDs/keys/encodings).
 */
static int parse_wlan_update_profile(const uint8_t *payload, size_t len, int be,
                                     wlan_profile_view *out)
{
    memset(out, 0, sizeof(*out));
    rbuf r;
    r_init(&r, payload, len, be);

    int is_null = 0;
    if (r_bool(&r, &is_null) != 0) return -1;
    out->is_null = is_null;

    if (!is_null) {
        int32_t identifier = 0, crypto_model = 0, auth_model = 0, channel = 0;
        int16_t key_number = 0;
        int bcast = 0, active = 0;
        if (r_i32(&r, &identifier) != 0) return -1;
        if (r_skip_opt_string(&r) != 0) return -1;            /* name */
        if (r_skip_opt_string_var_array(&r) != 0) return -1;  /* keys */
        if (r_i16(&r, &key_number) != 0) return -1;
        out->bcast_off = r.pos;
        if (r_bool(&r, &bcast) != 0) return -1;               /* sSIDBroadcast */
        out->ssid_broadcast = bcast;
        if (r_skip_opt_string(&r) != 0) return -1;            /* sSID */
        if (r_i32(&r, &crypto_model) != 0) return -1;
        if (r_i32(&r, &auth_model) != 0) return -1;
        if (r_bool(&r, &active) != 0) return -1;
        if (r_i32(&r, &channel) != 0) return -1;
    }

    out->profile_len = r.pos;
    int32_t valid_flag = 0;
    if (r_i32(&r, &valid_flag) != 0) return -1;
    if (r.pos != r.len) return -1;
    out->valid_flag = valid_flag;
    return 0;
}

static int r_proto_instance(rbuf *r, service_id *id, int with_key)
{
    if (r_take(r, id->uuid, 16) != 0 || r_u32(r, &id->handle) != 0) return -1;
    if (with_key) return r_take(r, id->key, 16);
    memset(id->key, 0, sizeof(id->key));
    return 0;
}

static int r_opt_blob16(rbuf *r, uint8_t out[16])
{
    int is_null = 0, arr_null = 0;
    int32_t n = 0;
    if (r_bool(r, &is_null) != 0 || is_null) return -1;
    if (r_bool(r, &arr_null) != 0 || arr_null) return -1;
    if (r_i32(r, &n) != 0 || n != 16) return -1;
    return r_take(r, out, 16);
}

static int r_opt_idl_instance(rbuf *r, int *present, service_id *out)
{
    int is_null = 0;
    if (r_bool(r, &is_null) != 0) return -1;
    if (is_null) { *present = 0; return 0; }
    *present = 1;
    if (r_opt_blob16(r, out->uuid) != 0 || r_u32(r, &out->handle) != 0 ||
        r_opt_blob16(r, out->key) != 0) return -1;
    return 0;
}

static int write_all_timeout(int fd, const uint8_t *buf, size_t len, int timeout_ms)
{
    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    size_t sent = 0;
    while (sent < len) {
        uint64_t now = now_ms();
        if (now >= deadline) { errno = ETIMEDOUT; return -1; }
        struct pollfd pfd = { .fd = fd, .events = POLLOUT };
        int rem = (int)(deadline - now);
        int pr = poll(&pfd, 1, rem > 1000 ? 1000 : rem);
        if (pr < 0) { if (errno == EINTR) continue; return -1; }
        if (pr == 0) continue;
        ssize_t w = write(fd, buf + sent, len - sent);
        if (w < 0) { if (errno == EINTR || errno == EAGAIN) continue; return -1; }
        if (w == 0) { errno = EPIPE; return -1; }
        sent += (size_t)w;
    }
    return 0;
}

static int read_exact_timeout(int fd, uint8_t *buf, size_t len, uint64_t deadline)
{
    size_t got = 0;
    while (got < len) {
        uint64_t now = now_ms();
        if (now >= deadline) { errno = ETIMEDOUT; return -1; }
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int rem = (int)(deadline - now);
        int pr = poll(&pfd, 1, rem > 500 ? 500 : rem);
        if (pr < 0) { if (errno == EINTR) continue; return -1; }
        if (pr == 0) continue;
        ssize_t r = read(fd, buf + got, len - got);
        if (r < 0) { if (errno == EINTR || errno == EAGAIN) continue; return -1; }
        if (r == 0) { errno = ECONNRESET; return -1; }
        got += (size_t)r;
    }
    return 0;
}

static int send_frame(int fd, const wbuf *w, int timeout_ms)
{
    uint8_t frame[4 + MAX_PACKET];
    uint32_t len = (uint32_t)w->len;
    frame[0] = (uint8_t)(len >> 24);
    frame[1] = (uint8_t)(len >> 16);
    frame[2] = (uint8_t)(len >> 8);
    frame[3] = (uint8_t)len;
    memcpy(frame + 4, w->buf, w->len);
    return write_all_timeout(fd, frame, 4 + w->len, timeout_ms);
}

static int recv_frame(int fd, uint8_t *body, size_t *out_len, int timeout_ms)
{
    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    uint8_t hdr[4];
    if (read_exact_timeout(fd, hdr, 4, deadline) != 0) return -1;
    uint32_t len = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) |
                   ((uint32_t)hdr[2] << 8)  | (uint32_t)hdr[3];
    if (len == 0 || len > MAX_PACKET) { errno = EPROTO; return -1; }
    if (read_exact_timeout(fd, body, len, deadline) != 0) return -1;
    *out_len = (size_t)len;
    return 0;
}

static int open_endpoint(const char *endpoint, int *initial_be)
{
    if (strncmp(endpoint, "tcp://", 6) == 0) {
        const char *hp = endpoint + 6;
        const char *colon = strrchr(hp, ':');
        if (!colon) return -1;
        char host[128];
        size_t hlen = (size_t)(colon - hp);
        if (hlen == 0 || hlen >= sizeof(host)) return -1;
        memcpy(host, hp, hlen);
        host[hlen] = '\0';
        int port = atoi(colon + 1);
        if (port <= 0 || port > 65535) return -1;
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return -1;
        int one = 1;
        (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons((uint16_t)port);
        if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) { close(fd); return -1; }
        if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) { close(fd); return -1; }
        *initial_be = 0;
        return fd;
    }
    int fd = open(endpoint, O_RDWR);
    if (fd < 0) return -1;
    *initial_be = 1; /* MU1316 QNX resman endpoints expect big-endian COMM INIT */
    return fd;
}

typedef struct {
    int fd;
    int be;
    int16_t agent_id;
    int16_t agent_epoch;
    int16_t broker_stub_id;
    int16_t agent_stub_id;
    int use_tcp_peer_base;
    int tcp_peer_port;
} broker_session;

static int broker_connect(broker_session *bs, const char *endpoint,
                          int16_t requested_agent_id, int timeout_ms)
{
    memset(bs, 0, sizeof(*bs));
    bs->fd = -1;
    int initial_be = 1;
    int fd = open_endpoint(endpoint, &initial_be);
    if (fd < 0) return -1;

    wbuf w;
    w_init(&w, initial_be, MSG_INIT);
    w_u8(&w, COMM_V5);
    /* Bit 15 (0x8000 == DYNAMIC_AGENT_ID_BIT) asks MU1316 broker for a dynamic agent ID. */
    w_i16(&w, requested_agent_id == 0 ? (int16_t)-32768 : requested_agent_id);
    w_i16(&w, 1);
    if (send_frame(fd, &w, timeout_ms) != 0) { close(fd); return -1; }

    uint8_t body[MAX_PACKET];
    size_t blen = 0;
    if (recv_frame(fd, body, &blen, timeout_ms) != 0 || blen < 1 || body[0] != MSG_ANNOUNCE_FEAT) {
        close(fd); return -1;
    }
    rbuf r;
    r_init(&r, body + 1, blen - 1, initial_be);
    int16_t peer_id = 0, peer_epoch = 0;
    uint8_t feat = 0;
    if (r_i16(&r, &peer_id) != 0 || r_u8(&r, &feat) != 0 || r_i16(&r, &peer_epoch) != 0 ||
        peer_id != BROKER_AGENT_ID || feat > 1) {
        close(fd); return -1;
    }
    int be = (feat == 1);

    w_init(&w, be, MSG_SET_FEATURE);
    w_u8(&w, feat);
    if (send_frame(fd, &w, timeout_ms) != 0) { close(fd); return -1; }

    if (recv_frame(fd, body, &blen, timeout_ms) != 0 || blen < 1 || body[0] != MSG_BROKER_ACK) {
        close(fd); return -1;
    }
    r_init(&r, body + 1, blen - 1, be);
    int16_t b_agent = 0, assigned_id = 0, assigned_epoch = 0;
    service_id b_inst, exp_broker;
    if (make_service_id(UUID_BROKER, 0, KEY_BROKER, &exp_broker) != 0 ||
        r_i16(&r, &b_agent) != 0 || r_proto_instance(&r, &b_inst, 1) != 0 ||
        r_i16(&r, &assigned_id) != 0 || r_i16(&r, &assigned_epoch) != 0 ||
        b_agent != BROKER_AGENT_ID || assigned_id <= 0 ||
        memcmp(b_inst.uuid, exp_broker.uuid, 16) != 0 ||
        memcmp(b_inst.key, exp_broker.key, 16) != 0) {
        close(fd); return -1;
    }

    w_init(&w, be, MSG_CREATE_STUB);
    w_i16(&w, assigned_id);
    w_i16(&w, 1);
    w_proto_instance(&w, &b_inst, 0);
    if (send_frame(fd, &w, timeout_ms) != 0) { close(fd); return -1; }

    if (recv_frame(fd, body, &blen, timeout_ms) != 0 || blen < 1 || body[0] != MSG_STUB_CREATED) {
        close(fd); return -1;
    }
    r_init(&r, body + 1, blen - 1, be);
    int16_t pid = 0, b_stub = 0;
    if (r_i16(&r, &pid) != 0 || r_i16(&r, &b_stub) != 0 || pid != 1 || b_stub <= 0) {
        close(fd); return -1;
    }

    service_id agent_svc;
    if (make_service_id(UUID_AGENT, (uint32_t)(uint16_t)assigned_id, KEY_AGENT, &agent_svc) != 0) {
        close(fd); return -1;
    }

    w_init(&w, be, MSG_CALL_METHOD);
    w_i16(&w, b_stub);
    w_i16(&w, BROKER_M_REGISTER_SERVICE);
    w_opt_idl_instance(&w, &agent_svc);
    w_u16(&w, (uint16_t)assigned_id);
    if (send_frame(fd, &w, timeout_ms) != 0) { close(fd); return -1; }

    w_init(&w, be, MSG_CALL_METHOD);
    w_i16(&w, b_stub);
    w_i16(&w, BROKER_M_ANNOUNCE);
    w_opt_idl_instance(&w, &agent_svc);
    if (send_frame(fd, &w, timeout_ms) != 0) { close(fd); return -1; }

    w_init(&w, be, MSG_PROXY_ALIVE);
    w_i16(&w, b_stub);
    if (send_frame(fd, &w, timeout_ms) != 0) { close(fd); return -1; }

    /* Accept Broker's Agent callback stub on the same duplex stream */
    int16_t agent_stub = 0;
    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    while (now_ms() < deadline) {
        int rem = (int)(deadline - now_ms());
        if (recv_frame(fd, body, &blen, rem > 0 ? rem : 1) != 0) { close(fd); return -1; }
        if (body[0] == MSG_CREATE_STUB) {
            r_init(&r, body + 1, blen - 1, be);
            int16_t rem_agent = 0, req_pid = 0;
            service_id req_inst;
            if (r_i16(&r, &rem_agent) != 0 || r_i16(&r, &req_pid) != 0 ||
                r_proto_instance(&r, &req_inst, 0) != 0) {
                close(fd); return -1;
            }
            agent_stub = 1;
            w_init(&w, be, MSG_STUB_CREATED);
            w_i16(&w, req_pid);
            w_i16(&w, agent_stub);
            if (send_frame(fd, &w, timeout_ms) != 0) { close(fd); return -1; }
        } else if (body[0] == MSG_PROXY_ALIVE) {
            r_init(&r, body + 1, blen - 1, be);
            int16_t s = 0;
            if (r_i16(&r, &s) == 0 && s == agent_stub && agent_stub > 0) break;
        } else if (body[0] == MSG_EXIT || body[0] == MSG_DROP) {
            close(fd); return -1;
        }
    }
    if (agent_stub <= 0) { close(fd); return -1; }

    bs->fd = fd;
    bs->be = be;
    bs->agent_id = assigned_id;
    bs->agent_epoch = assigned_epoch;
    bs->broker_stub_id = b_stub;
    bs->agent_stub_id = agent_stub;
    return 0;
}

static int broker_lookup(broker_session *bs, const service_id *svc,
                         uint16_t *home_agent_out, int timeout_ms)
{
    wbuf w;
    w_init(&w, bs->be, MSG_CALL_METHOD);
    w_i16(&w, bs->broker_stub_id);
    w_i16(&w, BROKER_M_LOOKUP_SERVICE);
    w_opt_idl_instance(&w, svc);
    w_u16(&w, (uint16_t)bs->agent_id);
    if (send_frame(bs->fd, &w, timeout_ms) != 0) return -1;

    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    uint8_t body[MAX_PACKET];
    size_t blen = 0;
    while (now_ms() < deadline) {
        int rem = (int)(deadline - now_ms());
        if (recv_frame(bs->fd, body, &blen, rem > 0 ? rem : 1) != 0) return -1;
        if (body[0] == MSG_PING) continue;
        if (body[0] == MSG_EXIT || body[0] == MSG_DROP) return -1;
        if (body[0] != MSG_CALL_METHOD) continue;

        rbuf r;
        r_init(&r, body + 1, blen - 1, bs->be);
        int16_t stub = 0, meth = 0;
        if (r_i16(&r, &stub) != 0 || r_i16(&r, &meth) != 0) return -1;
        if (stub != bs->agent_stub_id || meth != AGENT_M_SERVICE_UPDATE) continue;

        int arr_null = 0;
        int32_t count = 0;
        if (r_bool(&r, &arr_null) != 0 || arr_null) continue;
        if (r_i32(&r, &count) != 0 || count < 0 || count > 1024) return -1;
        for (int32_t i = 0; i < count; ++i) {
            int item_null = 0;
            if (r_bool(&r, &item_null) != 0) return -1;
            if (item_null) continue;
            int32_t action = 0, reason = 0;
            int present = 0;
            service_id got;
            uint16_t home = 0;
            if (r_i32(&r, &action) != 0 || r_i32(&r, &reason) != 0 ||
                r_opt_idl_instance(&r, &present, &got) != 0 || r_u16(&r, &home) != 0) {
                return -1;
            }
            if (!present) continue;
            if (memcmp(got.uuid, svc->uuid, 16) == 0 && got.handle == svc->handle) {
                if (action != 0 || reason != 0) {
                    errno = ENOENT;
                    return -2;
                }
                *home_agent_out = home;
                return 0;
            }
        }
    }
    errno = ETIMEDOUT;
    return -1;
}

static void broker_close(broker_session *bs)
{
    if (bs->fd < 0) return;
    service_id agent_svc;
    if (make_service_id(UUID_AGENT, (uint32_t)(uint16_t)bs->agent_id, KEY_AGENT, &agent_svc) == 0) {
        wbuf w;
        w_init(&w, bs->be, MSG_CALL_METHOD);
        w_i16(&w, bs->broker_stub_id);
        w_i16(&w, BROKER_M_UNREGISTER);
        w_opt_idl_instance(&w, &agent_svc);
        w_u16(&w, (uint16_t)bs->agent_id);
        (void)send_frame(bs->fd, &w, 500);
    }
    close(bs->fd);
    bs->fd = -1;
}

static const char *resolve_endpoint(uint16_t home_agent, char *buf, size_t cap)
{
    const char *env_map = getenv("CARPLAY_PEER_ENDPOINTS");
    if (env_map && *env_map) {
        /* Optional test override: "104=tcp://127.0.0.1:...,316=tcp://..." */
        char key[16];
        snprintf(key, sizeof(key), "%u=", (unsigned)home_agent);
        size_t klen = strlen(key);
        const char *p = env_map;
        while (*p) {
            const char *comma = strchr(p, ',');
            size_t tok_len = comma ? (size_t)(comma - p) : strlen(p);
            if (tok_len > klen && memcmp(p, key, klen) == 0 && tok_len - klen < cap) {
                memcpy(buf, p + klen, tok_len - klen);
                buf[tok_len - klen] = '\0';
                return buf;
            }
            if (!comma) break;
            p = comma + 1;
        }
    }
    switch (home_agent) {
    case BROKER_AGENT_ID:      return "/dev/eso/broker";
    case PERSISTENCE_AGENT_ID: return "/dev/eso/persistence";
    case BLUETOOTH_AGENT_ID:   return "/dev/eso/bluetooth";
    case CONMAN_AGENT_ID:      return "/dev/eso/connectionmanager";
    default: return NULL;
    }
}

typedef struct {
    int fd;
    int be;
    int16_t req_stub_id;
    int16_t rep_stub_id;
} rr_peer;

static int peer_connect(rr_peer *p, const broker_session *bs, const char *endpoint,
                        uint16_t peer_agent_id, const service_id *req, const service_id *rep,
                        int timeout_ms)
{
    memset(p, 0, sizeof(*p));
    p->fd = -1;
    int initial_be = 1;
    int fd = open_endpoint(endpoint, &initial_be);
    if (fd < 0) return -1;

    wbuf w;
    w_init(&w, initial_be, MSG_INIT);
    w_u8(&w, COMM_V5);
    w_i16(&w, bs->agent_id);
    w_i16(&w, bs->agent_epoch);
    if (send_frame(fd, &w, timeout_ms) != 0) { close(fd); return -1; }

    uint8_t body[MAX_PACKET];
    size_t blen = 0;
    if (recv_frame(fd, body, &blen, timeout_ms) != 0 || blen < 1 || body[0] != MSG_ANNOUNCE_FEAT) {
        close(fd); return -1;
    }
    rbuf r;
    r_init(&r, body + 1, blen - 1, initial_be);
    uint16_t got_peer = 0, got_epoch = 0;
    uint8_t feat = 0;
    if (r_u16(&r, &got_peer) != 0 || r_u8(&r, &feat) != 0 || r_u16(&r, &got_epoch) != 0 ||
        got_peer != peer_agent_id || feat > 1) {
        close(fd); return -1;
    }
    int be = (feat == 1);

    w_init(&w, be, MSG_SET_FEATURE);
    w_u8(&w, feat);
    if (send_frame(fd, &w, timeout_ms) != 0) { close(fd); return -1; }

    w_init(&w, be, MSG_CREATE_RRSTUB);
    w_i16(&w, bs->agent_id);
    w_i16(&w, 1); /* proxy_id */
    w_raw(&w, req->uuid, 16);
    w_i32(&w, (int32_t)req->handle);
    w_raw(&w, rep->uuid, 16);
    w_i32(&w, (int32_t)rep->handle);
    w_i16(&w, 1); /* desired reply stub id */
    if (send_frame(fd, &w, timeout_ms) != 0) { close(fd); return -1; }

    if (recv_frame(fd, body, &blen, timeout_ms) != 0 || blen < 1 || body[0] != MSG_RRSTUB_CREATED) {
        close(fd); return -1;
    }
    r_init(&r, body + 1, blen - 1, be);
    int16_t proxy_id = 0, req_stub = 0, rep_proxy = 0;
    if (r_i16(&r, &proxy_id) != 0 || r_i16(&r, &req_stub) != 0 || r_i16(&r, &rep_proxy) != 0 ||
        proxy_id != 1 || req_stub <= 0 || rep_proxy <= 0) {
        close(fd); return -1;
    }

    w_init(&w, be, MSG_PROXY_ALIVE);
    w_i16(&w, req_stub);
    if (send_frame(fd, &w, timeout_ms) != 0) { close(fd); return -1; }

    p->fd = fd;
    p->be = be;
    p->req_stub_id = req_stub;
    p->rep_stub_id = 1;
    return 0;
}

static void peer_close(rr_peer *p)
{
    if (p->fd < 0) return;
    wbuf w;
    w_init(&w, p->be, MSG_DESTROY_STUB);
    w_i16(&w, p->req_stub_id);
    (void)send_frame(p->fd, &w, 250);
    close(p->fd);
    p->fd = -1;
}

static int peer_call_i32_reply(rr_peer *p, int16_t call_method,
                               const uint8_t *args, size_t arg_len,
                               int16_t expect_reply_method, int16_t async_exc_method,
                               int32_t *out_code, int timeout_ms)
{
    wbuf w;
    w_init(&w, p->be, MSG_CALL_METHOD);
    w_i16(&w, p->req_stub_id);
    w_i16(&w, call_method);
    if (arg_len > 0) w_raw(&w, args, arg_len);
    if (send_frame(p->fd, &w, timeout_ms) != 0) return -1;

    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    uint8_t body[MAX_PACKET];
    size_t blen = 0;
    while (now_ms() < deadline) {
        int rem = (int)(deadline - now_ms());
        if (recv_frame(p->fd, body, &blen, rem > 0 ? rem : 1) != 0) return -1;
        if (body[0] == MSG_PING) continue;
        if (body[0] == MSG_EXIT || body[0] == MSG_DROP || body[0] == MSG_DESTROY_STUB) {
            errno = ECONNRESET;
            return -1;
        }
        if (body[0] != MSG_CALL_METHOD) continue;

        rbuf r;
        r_init(&r, body + 1, blen - 1, p->be);
        int16_t stub = 0, meth = 0;
        if (r_i16(&r, &stub) != 0 || r_i16(&r, &meth) != 0) return -1;
        if (stub != p->rep_stub_id) continue;

        if (meth == expect_reply_method) {
            int32_t code = 0;
            if (r_i32(&r, &code) != 0) return -1;
            *out_code = code;
            return 0;
        }
        if (meth == async_exc_method) {
            int32_t err_code = 0, req_type = 0;
            char msg[160] = {0};
            if (r_i32(&r, &err_code) == 0) {
                (void)r_opt_string(&r, msg, sizeof(msg));
                (void)r_i32(&r, &req_type);
            }
            fprintf(stderr, "carplay_install_prep: asyncException err=%d req=%d msg=%s\n",
                    (int)err_code, (int)req_type, msg);
            *out_code = err_code ? err_code : -1;
            return 1;
        }
    }
    errno = ETIMEDOUT;
    return -1;
}

static int wlan_ensure_ssid_broadcast(rr_peer *wlan, int timeout_ms)
{
    wbuf sub;
    w_init(&sub, wlan->be, MSG_CALL_METHOD);
    w_i16(&sub, wlan->req_stub_id);
    w_i16(&sub, WLAN_M_SET_NOTIF_ARR);
    w_bool(&sub, 0); /* non-null int32[] */
    w_u32(&sub, 1U);
    w_i32(&sub, WLAN_ATTR_PROFILE);
    if (send_frame(wlan->fd, &sub, timeout_ms) != 0) {
        fprintf(stderr, "carplay_install_prep: DSIWLAN setNotification(ATTR_PROFILE) send failed: %s\n",
                strerror(errno));
        return -1;
    }

    static uint8_t profile_copy[MAX_PACKET];
    wlan_profile_view pv;
    memset(&pv, 0, sizeof(pv));
    int got_profile = 0;

    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    uint8_t body[MAX_PACKET];
    size_t blen = 0;
    while (now_ms() < deadline) {
        int rem = (int)(deadline - now_ms());
        if (recv_frame(wlan->fd, body, &blen, rem > 0 ? rem : 1) != 0) {
            fprintf(stderr, "carplay_install_prep: DSIWLAN updateProfile wait failed: %s\n",
                    strerror(errno));
            break;
        }
        if (body[0] == MSG_PING) continue;
        if (body[0] == MSG_EXIT || body[0] == MSG_DROP || body[0] == MSG_DESTROY_STUB) {
            errno = ECONNRESET;
            fprintf(stderr, "carplay_install_prep: DSIWLAN peer closed while waiting for updateProfile\n");
            return -1;
        }
        if (body[0] != MSG_CALL_METHOD) continue;

        rbuf r;
        r_init(&r, body + 1, blen - 1, wlan->be);
        int16_t stub = 0, meth = 0;
        if (r_i16(&r, &stub) != 0 || r_i16(&r, &meth) != 0) return -1;
        if (stub != wlan->rep_stub_id) continue;

        if (meth == WLAN_R_ASYNC_EXC) {
            int32_t err_code = 0, req_type = 0;
            char msg[160] = {0};
            if (r_i32(&r, &err_code) == 0) {
                (void)r_opt_string(&r, msg, sizeof(msg));
                (void)r_i32(&r, &req_type);
            }
            fprintf(stderr, "carplay_install_prep: DSIWLAN updateProfile asyncException err=%d req=%d msg=%s\n",
                    (int)err_code, (int)req_type, msg);
            return -1;
        }
        if (meth != WLAN_R_UPDATE_PROFILE) continue;

        size_t plen = blen - 5U;
        if (parse_wlan_update_profile(body + 5, plen, wlan->be, &pv) != 0) {
            fprintf(stderr, "carplay_install_prep: DSIWLAN updateProfile parse failed (len=%zu)\n", plen);
            return -1;
        }
        if (pv.valid_flag != DSI_ATTR_VALID) continue;
        if (pv.is_null) {
            fprintf(stderr, "carplay_install_prep: DSIWLAN updateProfile returned NULL profile\n");
            return -1;
        }
        if (pv.profile_len == 0 || pv.profile_len > MAX_PACKET - 16U || pv.bcast_off >= pv.profile_len) {
            fprintf(stderr, "carplay_install_prep: DSIWLAN updateProfile invalid bounds (len=%zu off=%zu)\n",
                    pv.profile_len, pv.bcast_off);
            return -1;
        }
        memcpy(profile_copy, body + 5, pv.profile_len);
        got_profile = 1;
        break;
    }

    wbuf unsub;
    w_init(&unsub, wlan->be, MSG_CALL_METHOD);
    w_i16(&unsub, wlan->req_stub_id);
    w_i16(&unsub, WLAN_M_CLEAR_NOTIF_ARR);
    w_bool(&unsub, 0);
    w_u32(&unsub, 1U);
    w_i32(&unsub, WLAN_ATTR_PROFILE);
    (void)send_frame(wlan->fd, &unsub, 500);

    if (!got_profile) {
        fprintf(stderr, "carplay_install_prep: DSIWLAN updateProfile timed out\n");
        return -1;
    }

    if (pv.ssid_broadcast != 0) {
        fprintf(stderr, "carplay_install_prep: DSIWLAN SSID broadcast already enabled\n");
        return 0;
    }

    profile_copy[pv.bcast_off] = 0xFF; /* ESO DefaultSerializerBase.putBool(true) */
    int32_t prof_code = -1;
    int set_timeout = timeout_ms < 10000 ? 10000 : timeout_ms;
    int rc = peer_call_i32_reply(wlan, WLAN_M_SET_PROFILE, profile_copy, pv.profile_len,
                                 WLAN_R_SET_PROFILE, WLAN_R_ASYNC_EXC, &prof_code, set_timeout);
    if (rc == 0 && prof_code == 0) {
        fprintf(stderr, "carplay_install_prep: DSIWLAN enabled SSID broadcast (BroadcastSSID=1) OK\n");
        return 0;
    }
    fprintf(stderr, "carplay_install_prep: DSIWLAN setProfile(sSIDBroadcast=1) failed rc=%d code=%d\n",
            rc, (int)prof_code);
    return -1;
}

static int connect_service(broker_session *bs, const char *label,
                           const char *req_uuid, const char *req_key,
                           const char *rep_uuid, const char *rep_key,
                           rr_peer *peer_out, int timeout_ms)
{
    service_id req, rep;
    if (make_service_id(req_uuid, 0, req_key, &req) != 0 ||
        make_service_id(rep_uuid, 1, rep_key, &rep) != 0) {
        return -1;
    }
    uint16_t home_agent = 0;
    int lrc = broker_lookup(bs, &req, &home_agent, timeout_ms);
    if (lrc != 0) {
        fprintf(stderr, "carplay_install_prep: %s not available in broker (rc=%d errno=%d)\n",
                label, lrc, errno);
        return -1;
    }
    char ep_buf[128];
    const char *endpoint = resolve_endpoint(home_agent, ep_buf, sizeof(ep_buf));
    if (!endpoint) {
        fprintf(stderr, "carplay_install_prep: unknown endpoint for %s agent=%u\n",
                label, (unsigned)home_agent);
        return -1;
    }
    if (peer_connect(peer_out, bs, endpoint, home_agent, &req, &rep, timeout_ms) != 0) {
        fprintf(stderr, "carplay_install_prep: connect %s (%s agent=%u) failed: %s\n",
                label, endpoint, (unsigned)home_agent, strerror(errno));
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *broker_addr = getenv("CARPLAY_BROKER_ADDR");
    if (!broker_addr || !*broker_addr) broker_addr = "/dev/eso/broker";
    int timeout_ms = 5000;
    int do_reset_bt = 0;
    int do_enable_wifi = 0;
    int do_flush_db = 0;
    int16_t req_agent_id = 0;
    const char *env_aid = getenv("CARPLAY_COMM_AGENT_ID");
    if (env_aid && *env_aid) req_agent_id = (int16_t)atoi(env_aid);

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--broker") == 0 && i + 1 < argc) {
            broker_addr = argv[++i];
        } else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
            timeout_ms = atoi(argv[++i]);
            if (timeout_ms < 500) timeout_ms = 500;
        } else if (strcmp(argv[i], "--reset-bt") == 0 && i + 1 < argc) {
            do_reset_bt = atoi(argv[++i]) != 0;
        } else if (strcmp(argv[i], "--enable-wifi") == 0 && i + 1 < argc) {
            do_enable_wifi = atoi(argv[++i]) != 0;
        } else if (strcmp(argv[i], "--flush-db") == 0 && i + 1 < argc) {
            do_flush_db = atoi(argv[++i]) != 0;
        } else if (strcmp(argv[i], "--agent-id") == 0 && i + 1 < argc) {
            req_agent_id = (int16_t)atoi(argv[++i]);
        } else {
            fprintf(stderr, "usage: carplay_install_prep [--broker ADDR] [--timeout MS] "
                            "[--agent-id N] [--reset-bt 0|1] [--enable-wifi 0|1] [--flush-db 0|1]\n");
            return 2;
        }
    }

    if (!do_reset_bt && !do_enable_wifi && !do_flush_db) return 0;

    broker_session bs;
    if (broker_connect(&bs, broker_addr, req_agent_id, timeout_ms) != 0) {
        fprintf(stderr, "carplay_install_prep: broker handshake failed on %s: %s\n",
                broker_addr, strerror(errno));
        return 75;
    }
    fprintf(stderr, "carplay_install_prep: connected to %s as agent=%d epoch=%d (be=%d)\n",
            broker_addr, (int)bs.agent_id, (int)bs.agent_epoch, bs.be);

    int failures = 0;

    if (do_reset_bt) {
        rr_peer bt;
        if (connect_service(&bs, "DSIBluetooth", UUID_BT_REQ, KEY_BT_REQ,
                            UUID_BT_REP, KEY_BT_REP, &bt, timeout_ms) == 0) {
            int32_t code = -1;
            int rc = peer_call_i32_reply(&bt, BT_M_RESTORE_FACTORY, NULL, 0,
                                         BT_R_RESTORE_FACTORY, BT_R_ASYNC_EXC, &code, timeout_ms);
            peer_close(&bt);
            if (rc == 0 && code == 0) {
                fprintf(stderr, "carplay_install_prep: DSIBluetooth.requestRestoreFactorySettings OK\n");
            } else {
                fprintf(stderr, "carplay_install_prep: DSIBluetooth factory reset failed rc=%d code=%d\n",
                        rc, (int)code);
                ++failures;
            }
        } else {
            ++failures;
        }
    }

    if (do_enable_wifi) {
        rr_peer wlan;
        if (connect_service(&bs, "DSIWLAN", UUID_WLAN_REQ, KEY_WLAN_REQ,
                            UUID_WLAN_REP, KEY_WLAN_REP, &wlan, timeout_ms) == 0) {
            int wlan_op_timeout = timeout_ms < 10000 ? 10000 : timeout_ms;
            wbuf role_arg;
            role_arg.be = wlan.be;
            role_arg.len = 0;
            w_i32(&role_arg, WLAN_ROLE_AP);
            int32_t role_code = -1;
            int r1 = peer_call_i32_reply(&wlan, WLAN_M_SET_ROLE, role_arg.buf, role_arg.len,
                                         WLAN_R_SET_ROLE, WLAN_R_ASYNC_EXC, &role_code, wlan_op_timeout);

            wbuf rf_arg;
            rf_arg.be = wlan.be;
            rf_arg.len = 0;
            w_bool(&rf_arg, 1);
            int32_t rf_code = -1;
            int r2 = peer_call_i32_reply(&wlan, WLAN_M_SET_RF_ACTIVE, rf_arg.buf, rf_arg.len,
                                         WLAN_R_SET_RF_ACTIVE, WLAN_R_ASYNC_EXC, &rf_code, wlan_op_timeout);
            if (r1 == 0 && role_code == 0 && r2 == 0 && rf_code == 0) {
                fprintf(stderr, "carplay_install_prep: DSIWLAN AP role=1 & RFActive=1 OK\n");
                if (wlan_ensure_ssid_broadcast(&wlan, timeout_ms) != 0) {
                    ++failures;
                }
            } else {
                fprintf(stderr, "carplay_install_prep: DSIWLAN enable failed role=(%d,%d) rf=(%d,%d)\n",
                        r1, (int)role_code, r2, (int)rf_code);
                ++failures;
            }
            peer_close(&wlan);
        } else {
            ++failures;
        }
    }

    if (do_flush_db) {
        rr_peer pers;
        if (connect_service(&bs, "DSIPersistence", UUID_PERS_REQ, KEY_PERS_REQ,
                            UUID_PERS_REP, KEY_PERS_REP, &pers, timeout_ms) == 0) {
            int32_t err = -1;
            int rc = peer_call_i32_reply(&pers, PERS_M_FLUSH_SQL, NULL, 0,
                                         PERS_R_FLUSH_SQL, PERS_R_ASYNC_EXC, &err,
                                         timeout_ms < 10000 ? 10000 : timeout_ms);
            peer_close(&pers);
            if (rc == 0 && err == 0) {
                fprintf(stderr, "carplay_install_prep: DSIPersistence.flushSQLDatabase OK\n");
            } else {
                fprintf(stderr, "carplay_install_prep: DSIPersistence.flushSQLDatabase failed rc=%d err=%d\n",
                        rc, (int)err);
                ++failures;
            }
        } else {
            ++failures;
        }
    }

    broker_close(&bs);
    return failures == 0 ? 0 : 1;
}
