#include "wireless_hook.h"
#include "pairing.h"
#include "stock210_abi.h"
#include "media.h"
#include "iap_channel.h"
#include "advertisement.h"
#include "peer_health.h"
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

DEFINE_LOG_MODULE(WIRELESS);
#define CONNECTIONS 8
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static cp_pair_store *store;
static int enabled;
static void *http_server, *http_queue;
static int admission_closed, advertisement_failed;
static int session_seen;
static void (*queue_retain)(void *), (*queue_release)(void *);
static void (*queue_sync)(void *,void *,void (*)(void *));
static void (*queue_async)(void *,void *,void (*)(void *));
static struct connection {
    void *http;
    int fd, commit_pending;
    int refusal_logged;
    void *record_pending_session;
    int record_pending_state; /* 0=none, 1=awaiting status line, 2=200 OK in flight */
    uint8_t events_shutdown_pending;
    cp_pair_connection *pair;
    struct cp_peer_health health;
} connections[CONNECTIONS];

static struct connection *find_connection(void *http, int fd)
{
    size_t i;
    for (i = 0; i < CONNECTIONS; ++i)
        if (connections[i].http && (http ? connections[i].http == http : connections[i].fd == fd))
            return &connections[i];
    return NULL;
}

/* Close a directory of ours to other users. The mode is read and changed on one
 * descriptor, so both apply to the same directory. Returns the loose mode that
 * was tightened, 0 when there was nothing to do, or -1. */
static int tighten_private_dir(const char *path)
{
    struct stat opened, named;
    int result = -1;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOCTTY);
    if (fd < 0) return -1;
    /* QNX 6.5 has no O_NOFOLLOW: lstat tells whether the path was a symlink. */
    if (fstat(fd, &opened) == 0 && S_ISDIR(opened.st_mode) &&
        opened.st_uid == geteuid() && lstat(path, &named) == 0 &&
        named.st_dev == opened.st_dev && named.st_ino == opened.st_ino) {
        if (!(opened.st_mode & 077)) result = 0;
        else if (fchmod(fd, 0700) == 0) result = (int)(opened.st_mode & 0777);
    }
    close(fd);
    return result;
}

static void wireless_init(void)
{
    const char *directory = getenv("CP_PAIRING_DIR");
    int err;
    if (!cp_wireless_feature_enabled("CP_WIRELESS_PAIRING")) return;
    if (!directory) directory = "/mnt/persist/carplay/pairing";
    if (!strcmp(directory, "/mnt/persist/carplay/pairing")) {
        int loose;
        if (mkdir("/mnt/persist/carplay", 0700) != 0 && errno != EEXIST) {
            LOG_ERROR(LOG_MODULE, "pairing parent unavailable errno=%d", errno);
            return;
        }
        (void)tighten_private_dir("/mnt/persist/carplay");
        loose = tighten_private_dir(directory);
        if (loose > 0)
            LOG_WARN(LOG_MODULE, "tightened loose pairing dir mode %04o -> 0700",
                     (unsigned)loose);
    }
    pthread_mutex_lock(&lock);
    err = cp_pair_store_open(directory, &store);
    enabled = err == 0;
    pthread_mutex_unlock(&lock);
    if (err) LOG_ERROR(LOG_MODULE, "pairing store unavailable status=%d%s", err, ap_status(err));
    else {
        cp_iap_channel_set_tick_fn(cp_media_events_check_stall);
        LOG_WARN(LOG_MODULE, "stock210 pairing store ready; receiver readiness awaits guarded HTTP/media");
    }
}

static int cp_wireless_dispatch_async_http(void (*fn)(void *), void *ctx)
{
    void *queue = NULL;
    void (*async_fn)(void *, void *, void (*)(void *)) = NULL;
    void (*rel_fn)(void *) = NULL;
    if (!fn) return -1;
    pthread_mutex_lock(&lock);
    if (http_queue && queue_async && queue_retain && queue_release) {
        queue = http_queue;
        async_fn = queue_async;
        rel_fn = queue_release;
        queue_retain(queue);
    }
    pthread_mutex_unlock(&lock);
    if (!queue) return -1;
    async_fn(queue, ctx, fn);
    rel_fn(queue);
    return 0;
}

void cp_wireless_http_created(void *server)
{
    pthread_mutex_lock(&lock);
    http_server=server;
    pthread_mutex_unlock(&lock);
}

void cp_wireless_http_queue(void *server,void *queue)
{
    void *previous=NULL;
    pthread_mutex_lock(&lock);
    if(server==http_server && queue) {
        queue_retain=(void (*)(void *))dlsym(RTLD_NEXT,"dispatch_retain");
        queue_release=(void (*)(void *))dlsym(RTLD_NEXT,"dispatch_release");
        queue_sync=(void (*)(void *,void *,void (*)(void *)))dlsym(RTLD_NEXT,"dispatch_sync_f");
        queue_async=(void (*)(void *,void *,void (*)(void *)))dlsym(RTLD_NEXT,"dispatch_async_f");
        if(queue_retain && queue_release && queue_sync) {
            queue_retain(queue);previous=http_queue;http_queue=queue;
        }
    }
    pthread_mutex_unlock(&lock);
    if(previous)queue_release(previous);
    if(queue) cp_iap_channel_set_async_http_fn(cp_wireless_dispatch_async_http);
}

void cp_wireless_advertisement_failed(void)
{ pthread_mutex_lock(&lock);advertisement_failed=1;pthread_mutex_unlock(&lock); }

HOOK_EXPORT int carplay_wireless_receiver_ready(void)
{
    int ready;
    pthread_mutex_lock(&lock);
    ready=enabled && store && http_queue && !admission_closed && !advertisement_failed;
    pthread_mutex_unlock(&lock);
    return ready && cp_media_available() && cp_advertisement_available();
}

struct receiver_operation { void *server; unsigned operation; int result; };
static uint64_t monotonic_ms(void)
{
    struct timespec ts;
    if(clock_gettime(CLOCK_MONOTONIC,&ts))return 0;
    return (uint64_t)ts.tv_sec*1000+(unsigned)ts.tv_nsec/1000000;
}
static void receiver_on_queue(void *opaque)
{
    struct receiver_operation *op=opaque;
    unsigned i;
    /* 1=idle stop, 2=resume, 3=wired drain, 4=read-only status,
     * 5=sample peer health / shutdown only its silent authenticated socket.
     * Every SETUP
     * and connection finalizer runs on this same retained stock HTTP queue. */
    pthread_mutex_lock(&lock);
    if(op->operation==4 || op->operation==5) {
        unsigned flags=0;
        for(i=0;i<CONNECTIONS;++i) {
            struct connection *c=&connections[i];
            void *context=c->http?cp210_ptr(c->http,8):NULL;
            void *session=context?cp210_ptr(context,244):NULL;
            if(!session || !cp_pair_is_encrypted(c->pair))continue;
            session_seen=1; flags|=1;
            int started=*((volatile uint8_t *)session+702)!=0;
            if(started)flags|=2;
            if(op->operation==5) {
                uint64_t now_ms=monotonic_ms();
                if(c->events_shutdown_pending) {
                    if(c->health.session!=(uintptr_t)session ||
                       cp_media_shutdown_events(session)>=0)
                        c->events_shutdown_pending=0;
                }
                if(cp_peer_health_sample(&c->health,(uintptr_t)session,
                    started,cp210_get(session,488),cp210_get(session,496),
                    cp210_get(session,564),cp210_get(session,612),now_ms)) {
                    /* SDK fields are pinned: 488=data rx, 496=HTTP/screen
                     * activity, 564=accepted timing responses, 612=correlated
                     * responses rejected only for clock-sync RTT (>70 ms). The finalizer
                     * and ASI notification stay entirely native. */
                    LOG_WARN(LOG_MODULE,"wireless peer deadline expired (%s); closing control, screen and events sockets",
                             started?"silent 10s":"SETUP without RECORD 30s");
                    (void)shutdown(c->fd,SHUT_RDWR);
                    (void)cp_media_shutdown_screen(session);
                    if(cp_media_shutdown_events(session)<0)
                        c->events_shutdown_pending=1;
                } else if(started && !c->health.expired) {
                    struct cp_events_stall_info ev_stall;
                    if(cp_media_events_take_recovery(session,now_ms,&ev_stall)) {
                        c->health.expired=1;
                        LOG_WARN(LOG_MODULE,
                                 "wireless events stall deadline expired (fd=%d seq=%u kind=%s age_ms=%llu write_done=%d write_ms=%llu tx_eagain=%u rx_eagain=%u completed=%u); closing control, screen and events sockets",
                                 ev_stall.fd, ev_stall.seq, ev_stall.kind,
                                 (unsigned long long)ev_stall.age_ms, ev_stall.write_done,
                                 (unsigned long long)ev_stall.write_ms,
                                 ev_stall.tx_eagain, ev_stall.rx_eagain, ev_stall.completed);
                        (void)shutdown(c->fd,SHUT_RDWR);
                        (void)cp_media_shutdown_screen(session);
                        if(cp_media_shutdown_events(session)<0)
                            c->events_shutdown_pending=1;
                    }
                }
            }
        }
        op->result=(int)(flags | (session_seen?4:0));
        pthread_mutex_unlock(&lock);return;
    }
    if(op->operation==2) {
        admission_closed=0;op->result=0;pthread_mutex_unlock(&lock);return;
    }
    if(op->operation==1)for(i=0;i<CONNECTIONS;++i) {
        void *context=connections[i].http?cp210_ptr(connections[i].http,8):NULL;
        if(context && cp210_ptr(context,244)) {
            op->result=1;pthread_mutex_unlock(&lock);return;
        }
    }
    admission_closed=1;
    pthread_mutex_unlock(&lock);
    if(op->operation==3) {
        void (*stop)(void)=(void (*)(void))dlsym(RTLD_NEXT,"AirTunesServer_StopAllConnections");
        if(stop){stop();op->result=0;}
    } else {
        void *(*string)(void *,const char *,unsigned)=(void *(*)(void *,const char *,unsigned))dlsym(RTLD_NEXT,"CFStringCreateWithCString");
        void (*release)(void *)=(void (*)(void *))dlsym(RTLD_NEXT,"CFRelease");
        int (*control)(void *,unsigned,void *,void *,void *,void *)=(int (*)(void *,unsigned,void *,void *,void *,void *))dlsym(RTLD_NEXT,"AirPlayReceiverServerControl");
        void *command=string?string(NULL,"stopServer",0x08000100):NULL;
        if(command && release && control)op->result=control(op->server,1,command,NULL,NULL,NULL);
        if(command && release)release(command);
    }
}

/* The bridge supplies its retained stock server. No 280 server offsets/API. */
HOOK_EXPORT int carplay_wireless_receiver_control(void *server,unsigned operation)
{
    struct receiver_operation op={server,operation,-1};
    void **actual=(void **)dlsym(RTLD_NEXT,"gAirPlayReceiverServer");
    void *queue=NULL;
    if(!actual || *actual!=server || !server || operation<1 || operation>5)return -1;
    /* Sample Events stall state from the bridge poll thread BEFORE waiting on
     * http_queue so an http_queue stall (e.g. AudioStreamStop) never hides it. */
    if(operation==5)cp_media_events_check_stall();
    pthread_mutex_lock(&lock);
    if(http_queue && queue_sync && queue_retain && queue_release) {
        queue=http_queue;queue_retain(queue);
    }
    pthread_mutex_unlock(&lock);
    if(!queue)return -1;
    queue_sync(queue,&op,receiver_on_queue);
    queue_release(queue);
    return op.result;
}

/* Same process C seam for receiver_bridge. ID and EdPK are deliberately
 * separate outputs. This is identity availability, not full receiver readiness. */
HOOK_EXPORT int carplay_wireless_copy_pairing_identity(char *id, size_t capacity, uint8_t pk[32])
{
    char value[CP_PAIR_ID_MAX + 1];
    int err;
    pthread_mutex_lock(&lock);
    err = enabled && store ? cp_pair_identity(store, value, pk) : ENOENT;
    if (!err && (!id || capacity <= strlen(value))) err = ENOSPC;
    if (!err) strcpy(id, value);
    pthread_mutex_unlock(&lock);
    return err;
}

static int wireless_open(void *http)
{
    size_t i;
    int err = kNoMemoryErr;
    pthread_mutex_lock(&lock);
    if (!enabled) { pthread_mutex_unlock(&lock); return kBadReferenceErr; }
    for (i = 0; i < CONNECTIONS; ++i) if (!connections[i].http) {
        err = cp_pair_connection_create(store, &connections[i].pair);
        if (!err) {
            int cfd = (int)cp210_get(http, CP210_CNX_FD);
            cp_media_evict_event_fd(cfd);
            connections[i].http = http;
            connections[i].fd = cfd;
            /* Pairing/control bodies have a bounded allocation before dispatch. */
            cp210_set(cp210_ptr(http, CP210_CNX_REQUEST), CP210_MSG_BODY_LIMIT, CP_PAIR_BODY_MAX);
        }
        break;
    }
    pthread_mutex_unlock(&lock);
    return err;
}

static void wireless_close(void *http)
{
    size_t i;
    int active = 0;
    pthread_mutex_lock(&lock);
    struct connection *c = find_connection(http, -1);
    if (c) {
        cp_pair_connection_free(c->pair);
        memset(c, 0, sizeof(*c));
    }
    for (i = 0; i < CONNECTIONS; ++i) active |= connections[i].http != NULL;
    if (!active && !enabled) { cp_pair_store_close(store); store = NULL; }
    pthread_mutex_unlock(&lock);
}

static int token(void *message, size_t ptr_offset, size_t length_offset, const char *value)
{
    size_t n = cp210_get(message, length_offset);
    return n == strlen(value) && !memcmp(cp210_ptr(message, ptr_offset), value, n);
}

static int respond(void *http, void *request, int status, const void *body, size_t length)
{
    typedef int (*init_fn)(void *, const char *, int, const char *);
    typedef int (*body_fn)(void *, const char *, const void *, size_t);
    typedef int (*field_fn)(void *, const char *, const char *, ...);
    typedef int (*scan_fn)(const void *, size_t, const char *, const char *, ...);
    typedef int (*send_fn)(void *);
    init_fn init = (init_fn)dlsym(RTLD_NEXT, "HTTPHeader_InitResponse");
    body_fn set_body = (body_fn)dlsym(RTLD_NEXT, "HTTPMessageSetBody");
    field_fn field = (field_fn)dlsym(RTLD_NEXT, "HTTPHeader_SetField");
    scan_fn scan = (scan_fn)dlsym(RTLD_NEXT, "HTTPScanFHeaderValue");
    send_fn send_response = (send_fn)dlsym(RTLD_NEXT, "HTTPConnectionSendResponse");
    void *response = cp210_ptr(http, CP210_CNX_RESPONSE);
    uint8_t *header = (uint8_t *)response + CP210_MSG_HEADER;
    unsigned int seq;
    int err;
    if (!init || !set_body || !field || !scan || !send_response) return kBadReferenceErr;
    err = init(header, "HTTP/1.1", status, NULL);
    if (!err) err = set_body(response, "application/pairing+tlv8", body, length);
    if (!err) err = field(header, "Server", "%s", "AirTunes/210.81");
    if (!err && scan((uint8_t *)request + CP210_MSG_HEADER,
                     cp210_get(request, CP210_MSG_HEADER_LENGTH), "CSeq", "%u", &seq) == 1)
        err = field(header, "CSeq", "%u", seq);
    return err ? err : send_response(http);
}

/* Stock 210.81 has no pairing gate of its own. Before Pair Verify it may only
 * see a GET /info without a body, which the receiver bridge sends over loopback
 * as its readiness probe. A body would reach the stock plist parser. */
static int allowed_before_pairing(void *message)
{
    return token(message, CP210_MSG_METHOD_PTR, CP210_MSG_METHOD_LENGTH, "GET") &&
           token(message, CP210_MSG_PATH_PTR, CP210_MSG_PATH_LENGTH, "/info") &&
           !cp210_get(message, CP210_MSG_BODY_OFFSET);
}

static void sanitize_log_token(char *dst, size_t cap, const char *src, uint32_t length)
{
    if (!cap) return;
    if (!src || !length) { dst[0] = '\0'; return; }
    size_t n = length < cap - 1 ? (size_t)length : cap - 1;
    for (size_t i = 0; i < n; ++i) {
        unsigned char ch = (unsigned char)src[i];
        dst[i] = (ch >= 0x20 && ch < 0x7f) ? (char)ch : '?';
    }
    dst[n] = '\0';
}

/* Names the first refused request of a connection, to diagnose a phone that
 * cannot connect. Later refusals on the same connection stay silent. */
static void log_refusal(struct connection *c, void *message)
{
    if (c->refusal_logged) return;
    c->refusal_logged = 1;
    char method[65], path[65];
    sanitize_log_token(method, sizeof(method),
                       (const char *)cp210_ptr(message, CP210_MSG_METHOD_PTR),
                       cp210_get(message, CP210_MSG_METHOD_LENGTH));
    sanitize_log_token(path, sizeof(path),
                       (const char *)cp210_ptr(message, CP210_MSG_PATH_PTR),
                       cp210_get(message, CP210_MSG_PATH_LENGTH));
    (void)method;
    (void)path;
    LOG_WARN(LOG_MODULE, "refused before pairing: %s %s body=%u",
             method, path, (unsigned)cp210_get(message, CP210_MSG_BODY_OFFSET));
}

static int wireless_request(void *http, void *message, int *result)
{
    typedef int (*scan_fn)(const void *, size_t, const char *, const char *, ...);
    uint8_t *output = NULL;
    size_t length = 0;
    int verify, setup, done = 0, type = 0, err, status;
    pthread_mutex_lock(&lock);
    struct connection *c = find_connection(http, -1);
    if (!c) { pthread_mutex_unlock(&lock); return 0; }
    c->record_pending_session = NULL;
    c->record_pending_state = 0;
    verify = token(message, CP210_MSG_PATH_PTR, CP210_MSG_PATH_LENGTH, "/pair-verify");
    setup = token(message, CP210_MSG_PATH_PTR, CP210_MSG_PATH_LENGTH, "/pair-setup");
    if (!verify && !setup) {
        int media_setup = token(message, CP210_MSG_METHOD_PTR, CP210_MSG_METHOD_LENGTH, "SETUP");
        if (media_setup && admission_closed) {
            *result = respond(http, message, 503, NULL, 0);
            pthread_mutex_unlock(&lock);
            return 1;
        }
        if (!cp_pair_is_encrypted(c->pair) && !allowed_before_pairing(message)) {
            log_refusal(c, message);
            *result = respond(http, message, 403, NULL, 0);
            pthread_mutex_unlock(&lock);
            return 1;
        }
        if (media_setup) {
            int media_err = cp_media_enabled() ? cp_media_normalize_setup(message) : kUnsupportedErr;
            if (!media_err) { pthread_mutex_unlock(&lock); return 0; }
            *result = respond(http, message, 461, NULL, 0);
            pthread_mutex_unlock(&lock);
            return 1;
        }
        if (token(message, CP210_MSG_METHOD_PTR, CP210_MSG_METHOD_LENGTH, "RECORD") &&
            cp_pair_is_encrypted(c->pair)) {
            void *context = cp210_ptr(http, 8);
            void *session = context ? cp210_ptr(context, 244) : NULL;
            if (session) {
                c->record_pending_session = session;
                c->record_pending_state = 1;
            }
            pthread_mutex_unlock(&lock);
            return 0;
        }
        pthread_mutex_unlock(&lock);
        return 0;
    }
    scan_fn scan = (scan_fn)dlsym(RTLD_NEXT, "HTTPScanFHeaderValue");
    if (!token(message, CP210_MSG_METHOD_PTR, CP210_MSG_METHOD_LENGTH, "POST")) status = 405;
    else if (!scan || scan((uint8_t *)message + CP210_MSG_HEADER,
                           cp210_get(message, CP210_MSG_HEADER_LENGTH), "X-Apple-HKP", "%d", &type) != 1) status = 403;
    else if (c->commit_pending || cp_pair_is_encrypted(c->pair) ||
             cp210_get(message, CP210_MSG_EXTRA_LENGTH)) status = 400;
    else {
        err = cp_pair_exchange(c->pair, verify, cp210_ptr(message, CP210_MSG_BODY_PTR),
                               cp210_get(message, CP210_MSG_BODY_OFFSET), &output, &length, &done);
        if (err) LOG_WARN(LOG_MODULE, "pairing exchange failed verify=%d status=%d%s", verify, err, ap_status(err));
        status = err ? 400 : 200;
        if (!err && verify && done) c->commit_pending = 1;
    }
    *result = respond(http, message, status, output, length);
    if (*result) c->commit_pending = 0;
    free(output);
    pthread_mutex_unlock(&lock);
    return 1;
}

static int wireless_read(int fd, void *message, int *result)
{
    /* Events sockets run on libdispatch's main_queue; handle them via media.c's
     * lock-free fd pre-check + event_lock BEFORE taking wireless_hook's global
     * lock so a slow SETUP/cp_media_prepare never blocks Events HID/control I/O. */
    if (cp_media_event_read(fd, message, result)) return 1;
    int handled = 0;
    pthread_mutex_lock(&lock);
    struct connection *c = find_connection(NULL, fd);
    if (c && cp_pair_is_encrypted(c->pair)) {
        *result = cp210_read_message(c->pair, message);
        handled = 1;
    }
    pthread_mutex_unlock(&lock);
    return handled;
}

static int response_status_ok(struct iovec *const *vectors, const int *count)
{
    if (!vectors || !*vectors || !count || *count <= 0) return 0;
    const char *p = (const char *)(*vectors)[0].iov_base;
    size_t n = (*vectors)[0].iov_len;
    if (!p || n < 12) return 0;
    if (memcmp(p, "RTSP/", 5) != 0 && memcmp(p, "HTTP/", 5) != 0) return 0;
    size_t line_end = 0;
    while (line_end < n && p[line_end] != '\r' && p[line_end] != '\n') ++line_end;
    const char *sp = (const char *)memchr(p, ' ', line_end);
    if (!sp || (size_t)(sp - p) + 4 > line_end) return 0;
    return sp[1] == '2' && sp[2] == '0' && sp[3] == '0' &&
           ((size_t)(sp - p) + 4 == line_end || sp[4] == ' ');
}

static int wireless_write(int fd, struct iovec **vectors, int *count, int *result)
{
    if (cp_media_event_write(fd, vectors, count, result)) return 1;
    int handled = 0;
    void *record_session = NULL;
    pthread_mutex_lock(&lock);
    struct connection *c = find_connection(NULL, fd);
    if (c && cp_pair_is_encrypted(c->pair)) {
        if (c->record_pending_session && c->record_pending_state == 1) {
            if (response_status_ok(vectors, count)) {
                c->record_pending_state = 2;
            } else {
                c->record_pending_session = NULL;
                c->record_pending_state = 0;
            }
        }
        *result = cp_pair_writev(c->pair, vectors, count);
        handled = 1;
        if (c->record_pending_session && c->record_pending_state == 2) {
            if (*result == 0) {
                record_session = c->record_pending_session;
                c->record_pending_session = NULL;
                c->record_pending_state = 0;
            } else if (*result != EWOULDBLOCK && *result != EAGAIN) {
                c->record_pending_session = NULL;
                c->record_pending_state = 0;
            }
        }
    }
    pthread_mutex_unlock(&lock);
    if (record_session) cp_iap_channel_on_record(record_session);
    return handled;
}

static int wireless_write_done(int fd, int result)
{
    pthread_mutex_lock(&lock);
    struct connection *c = find_connection(NULL, fd);
    if (c && c->commit_pending && result == 0) {
        c->commit_pending = 0;
        result = cp_pair_commit(c->pair, fd);
    }
    pthread_mutex_unlock(&lock);
    return result;
}

static void wireless_shutdown(void)
{
    size_t i;
    int active = 0;
    cp_iap_channel_set_tick_fn(NULL);
    cp_iap_channel_shutdown();
    pthread_mutex_lock(&lock);
    enabled = 0;
    for (i = 0; i < CONNECTIONS; ++i) if (connections[i].http) {
        shutdown(connections[i].fd, SHUT_RDWR);
        active = 1;
    }
    /* Leave live contexts until the stock finalizer relinquishes each fd. */
    if (!active) { cp_pair_store_close(store); store = NULL; }
    pthread_mutex_unlock(&lock);
}

static void wireless_setup(hook_setup_ctx_t *setup)
{
    unsigned i;
    if (setup->result || !cp_dio_owner_is_wireless() || !cp_media_enabled()) return;
    pthread_mutex_lock(&lock);
    /* Never normalize a paired SETUP and then silently run legacy media if
     * the guarded stock context cannot be associated with its verifier. */
    setup->result = kStateErr;
    for (i = 0; i < CONNECTIONS; ++i) {
        struct connection *c = &connections[i];
        void *context = c->http ? cp210_ptr(c->http, 8) : NULL;
        if (context && cp210_ptr(context, 244) == setup->session && cp_pair_is_encrypted(c->pair)) {
            setup->result = cp_media_prepare(c->http, setup->session, setup->request, c->pair);
            break;
        }
    }
    pthread_mutex_unlock(&lock);
}

static void wireless_setup_response(hook_setup_ctx_t *setup)
{
    cp_media_setup_response(setup);
    cp_iap_channel_on_setup_response(setup);
}

static void wireless_teardown_request(void *session, void *request, int reason)
{
    cp_iap_channel_teardown(session, request);
    cp_media_teardown_request(session, request, reason);
}

static void wireless_teardown_final(void *session, void *request, int reason)
{
    if (!request) cp_iap_channel_teardown(session, NULL);
    cp_media_teardown(session, request, reason);
}

const hook_module_def_t wireless_module_def = {
    .name = "wireless", .priority = HOOK_PRIORITY_FIRST,
    .on_init = wireless_init, .on_shutdown = wireless_shutdown,
    .airplay = { .on_setup_request = wireless_setup,
                 .on_server_info_final = cp_advertisement_info,
                 .on_setup_response = wireless_setup_response,
                 .on_control = cp_iap_channel_on_control,
                 .on_teardown = wireless_teardown_request,
                 .on_teardown_final = wireless_teardown_final },
    .http = { .on_open = wireless_open, .on_close = wireless_close,
              .on_close_final = cp_media_forget,
              .on_request = wireless_request, .on_read = wireless_read,
              .on_write = wireless_write, .on_write_done = wireless_write_done }
};
