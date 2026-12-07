/*
 * hook.c — CarPlay wireless Virtual Cockpit relay for the Suding V851SE dongle
 *          (firmware 202503140028C, armv7l musl).
 *
 * Goal
 * ----
 * The iPhone only offers screen stream type 111 (instrument cluster) when the
 * receiver advertises the cluster display and negotiates altScreen/viewAreas.
 * Stock firmware strips the second display and cannot service 111.
 *
 * This preload library:
 *   1. interposes AirPlayReceiverSessionSetup (works: the SETUP call goes
 *      through the PLT in libAirPlay.so),
 *   2. for the control SETUP (request contains "features") appends
 *      altScreen + viewAreas to the response "enabledFeatures",
 *   3. for the media SETUP removes the type-111 descriptor from the request,
 *      lets stock set up 110, opens its own listener and appends
 *      {type:111, dataPort} to the response,
 *   4. accepts the iPhone's 111 TCP stream, derives the stream key
 *      (ChaCha20-Poly1305 with pair-verify, AES-CTR otherwise), decrypts the
 *      128-byte-header + body frames, and
 *   5. sets up a *second* AirPlay screen stream (type 111, cluster UUID)
 *      directly against the car's AirPlay receiver and forwards the frames,
 *      re-encrypted with the car session's AES-CTR key.
 *   6. interposes AirPlayCopyServerInfo to make sure the /info advert has
 *      extendedFeatures = [altScreen, viewAreas] (the display list itself is
 *      un-filtered by the 1-byte libSdCarplay patch).
 *
 * Build: see build.sh (zig cc -target arm-linux-musleabihf -marm ...)
 *
 * All function pointers are resolved with dlsym(RTLD_DEFAULT) after load;
 * no CF call is made in the constructor (libCoreUtils may not be ready yet).
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

/* The dongle's musl is old: force the plain dlsym symbol (no __dlsym_time64). */
extern void *dlsym(void *handle, const char *name) __asm__("dlsym");
#define RTLD_NEXT ((void *)-1L)
#define RTLD_DEFAULT ((void *)0)

#define UTF8 0x08000100u

#define ALT_SCREEN_TYPE 111
#define CLUSTER_UUID "C1057E12-A0D1-4E20-B0C0-1057E12A0D10"
#define CLUSTER_MAP_URL "maps:/car/instrumentcluster/map"
#define CLUSTER_W 1440
#define CLUSTER_H 542

/* Session layout (verified against libAirPlay.so AirPlayReceiverSessionSetup):
 *   +0x08c  sockaddr family
 *   +0x200  session AES key material (16 bytes)
 *   +0x3ec  pair-verify session pointer (non-NULL => ChaCha20-Poly1305)
 */
#define SESS_FAMILY 0x08c
#define SESS_AESKEY 0x200
#define SESS_PAIRVERIFY 0x3ec

/* libSdCarplay / libAirPlay / libCoreUtils API types */
typedef void *(*fn_cfstr)(void *, const char *, unsigned);
typedef void *(*fn_dict_new)(void *, long, const void *, const void *);
typedef void *(*fn_dict_copy)(void *, long, void *);
typedef void *(*fn_dict_get)(void *, const void *);
typedef void *(*fn_dict_get_typed)(void *, const void *, unsigned long, int *);
typedef int64_t (*fn_dict_get_i64)(void *, const void *, int *);
typedef void (*fn_dict_set_i64)(void *, const void *, int64_t);
typedef void (*fn_dict_set_val)(void *, const void *, const void *);
typedef void (*fn_dict_set_cstr)(void *, const void *, const char *, int);
typedef long (*fn_arr_count)(void *);
typedef void *(*fn_arr_at)(void *, long);
typedef void (*fn_arr_append)(void *, const void *);
typedef void (*fn_arr_remove)(void *, long);
typedef void *(*fn_arr_copy)(void *, long, void *);
typedef void *(*fn_arr_new)(void *, long, const void *);
typedef int (*fn_arr_ensure)(void **, const void *);
typedef unsigned long (*fn_typeid)(void);
typedef unsigned long (*fn_typeid_obj)(void *);
typedef void (*fn_release)(const void *);
typedef void *(*fn_retain)(const void *);
typedef int (*fn_equal)(const void *, const void *);
typedef void *(*fn_plist_new)(void *, int *, int);
typedef void *(*fn_plist_read)(const void *, int, int *);

typedef int (*fn_setup)(void *, void *, void **);
typedef void *(*fn_serverinfo)(void *, int, void **);
typedef int (*fn_sendcmd)(void *, void *, void *, void *);

typedef int (*fn_serversock)(int, int, int, int, int *, unsigned, int *);
typedef void (*fn_sockaddr_copy)(const void *, void *);
typedef void (*fn_sockaddr_setport)(void *, int);
typedef int (*fn_sockaddr_size)(const void *);
typedef void (*fn_qos)(int, int);

typedef void (*fn_derive_screen)(const void *, int, unsigned, unsigned, void *, void *);
typedef int (*fn_streamkeys)(void *, unsigned, unsigned, unsigned, void *, int, unsigned, void *);
typedef void (*fn_derive_sim)(const void *, int, const char *, int, const char *, int, void *, void *);
typedef void (*fn_uuidget)(void *);

typedef void (*fn_cc_init)(void *, const void *, const void *);
typedef void (*fn_cc_aad)(void *, const void *, int);
typedef int (*fn_cc_dec)(void *, const void *, int, void *);
typedef int (*fn_cc_ver)(void *, void *, const void *, int *);

typedef void (*fn_aes_init)(void *, const void *, const void *);
typedef void (*fn_aes_upd)(void *, void *, int, void *);

typedef int (*fn_http_msg_new)(void **);
typedef int (*fn_http_req_init)(void *, const char *, const char *, const char *);
typedef int (*fn_http_addf)(void *, const char *, const char *, ...);
typedef int (*fn_http_setbody)(void *, const char *, void *, int);
typedef int (*fn_http_send)(void *, void *);

typedef void *(*fn_sem_new)(long);
typedef int (*fn_sem_wait)(void *, uint64_t);
typedef int (*fn_sem_signal)(void *);

static fn_cfstr p_cfstr;
static fn_dict_new p_dict_new;
static fn_dict_copy p_dict_copy;
static fn_dict_get p_dict_get;
static fn_dict_get_typed p_dict_get_typed;
static fn_dict_get_i64 p_dict_get_i64;
static fn_dict_set_i64 p_dict_set_i64;
static fn_dict_set_val p_dict_set_val;
static fn_dict_set_cstr p_dict_set_cstr;
static fn_arr_count p_arr_count;
static fn_arr_at p_arr_at;
static fn_arr_append p_arr_append;
static fn_arr_remove p_arr_remove;
static fn_arr_copy p_arr_copy;
static fn_arr_new p_arr_new;
static fn_arr_ensure p_arr_ensure;
static fn_typeid p_arr_typeid;
static fn_typeid p_dict_typeid;
static fn_typeid_obj p_get_typeid;
static fn_release p_release;
static fn_retain p_retain;
static fn_equal p_equal;
static fn_plist_new p_plist_new;
static fn_plist_read p_plist_read;

static fn_setup p_setup_real;
static fn_serverinfo p_serverinfo_real;
static fn_sendcmd p_sendcmd;

static fn_serversock p_serversock;
static fn_sockaddr_copy p_sockaddr_copy;
static fn_sockaddr_setport p_sockaddr_setport;
static fn_sockaddr_size p_sockaddr_size;
static fn_qos p_qos;

static fn_derive_screen p_derive_screen;
static fn_streamkeys p_streamkeys;
static fn_derive_sim p_derive_sim;
static fn_uuidget p_uuidget;

static fn_cc_init p_cc_init;
static fn_cc_aad p_cc_aad;
static fn_cc_dec p_cc_dec;
static fn_cc_ver p_cc_ver;
static fn_aes_init p_aes_init;
static fn_aes_upd p_aes_upd;

static fn_http_msg_new p_http_msg_new;
static fn_http_req_init p_http_req_init;
static fn_http_addf p_http_addf;
static fn_http_setbody p_http_setbody;
static fn_http_send p_http_send;

static fn_sem_new p_sem_new;
static fn_sem_wait p_sem_wait;
static fn_sem_signal p_sem_signal;

/* data symbols provided by libSdCarplay / libCoreUtils */
static const void *p_dict_kcb;
static const void *p_dict_vcb;
static const void *p_arr_cb;
static void *p_gairplayclient;   /* void *gAirPlayClient        */
static void *p_gpeeraddr;        /* sockaddr gPeerAddr          */
static void *p_sessionaeskey;    /* uint8 sessionAesKey[16]     */
static void *p_pairverifyhk;     /* void *pairVerifySessionHomeKit */
static void *p_httpcseq;         /* int g_http_cseq             */

static volatile int g_ready;
static void *g_session;
static unsigned long long g_conn111;
static volatile int g_have111;

/* CF keys (created lazily inside the SETUP handler; never released) */
static pthread_mutex_t g_keys_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_keys_done;
static void *K_STREAMS, *K_TYPE, *K_DATAPORT, *K_CONNID, *K_UUID, *K_LATENCY;
static void *K_FEATURES, *K_ENABLED, *K_EXTENDED, *K_ALT, *K_VIEW;
static void *K_SHOWUI, *K_FORCEKF, *K_PARAMS, *K_URL, *K_DISPLAYS;
static void *S_ALT, *S_VIEW;

/* ------------------------------------------------------------------ */
/* logging (raw syscalls, no stdio lock)                              */
/* ------------------------------------------------------------------ */
static void logmsg(const char *fmt, ...) {
    char b[512];
    int n = 0;
    va_list ap;
    const char *tag = "[hook] ";
    while (*tag && n < (int)sizeof(b) - 2) b[n++] = *tag++;
    va_start(ap, fmt);
    n += vsnprintf(b + n, sizeof(b) - n - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof(b) - 2) n = sizeof(b) - 2;
    b[n++] = '\n';
    int fd = open("/mnt/UDISK/log/hook.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) { (void)write(fd, b, n); close(fd); }
}

/* ------------------------------------------------------------------ */
/* symbol resolution                                                  */
/* ------------------------------------------------------------------ */
static void *D(const char *n) { return dlsym(RTLD_DEFAULT, n); }

static int resolve_all(void) {
    p_cfstr = (fn_cfstr)D("CFStringCreateWithCString");
    p_dict_new = (fn_dict_new)D("CFDictionaryCreateMutable");
    p_dict_copy = (fn_dict_copy)D("CFDictionaryCreateMutableCopy");
    p_dict_get = (fn_dict_get)D("CFDictionaryGetValue");
    p_dict_get_typed = (fn_dict_get_typed)D("CFDictionaryGetTypedValue");
    p_dict_get_i64 = (fn_dict_get_i64)D("CFDictionaryGetInt64");
    p_dict_set_i64 = (fn_dict_set_i64)D("CFDictionarySetInt64");
    p_dict_set_val = (fn_dict_set_val)D("CFDictionarySetValue");
    p_dict_set_cstr = (fn_dict_set_cstr)D("CFDictionarySetCString");
    p_arr_count = (fn_arr_count)D("CFArrayGetCount");
    p_arr_at = (fn_arr_at)D("CFArrayGetValueAtIndex");
    p_arr_append = (fn_arr_append)D("CFArrayAppendValue");
    p_arr_remove = (fn_arr_remove)D("CFArrayRemoveValueAtIndex");
    p_arr_copy = (fn_arr_copy)D("CFArrayCreateMutableCopy");
    p_arr_new = (fn_arr_new)D("CFArrayCreateMutable");
    p_arr_ensure = (fn_arr_ensure)D("CFArrayEnsureCreatedAndAppend");
    p_arr_typeid = (fn_typeid)D("CFArrayGetTypeID");
    p_dict_typeid = (fn_typeid)D("CFDictionaryGetTypeID");
    p_get_typeid = (fn_typeid_obj)D("CFGetTypeID");
    p_release = (fn_release)D("CFRelease");
    p_retain = (fn_retain)D("CFRetain");
    p_equal = (fn_equal)D("CFEqual");
    p_plist_new = (fn_plist_new)D("CFBinaryPlistV0Create");
    p_plist_read = (fn_plist_read)D("CFBinaryPlistV0CreateWithData");

    p_sendcmd = (fn_sendcmd)D("AirPlayReceiverSessionSendCommand");
    p_serversock = (fn_serversock)D("ServerSocketOpen");
    p_sockaddr_copy = (fn_sockaddr_copy)D("SockAddrCopy");
    p_sockaddr_setport = (fn_sockaddr_setport)D("SockAddrSetPort");
    p_sockaddr_size = (fn_sockaddr_size)D("SockAddrGetSize");
    p_qos = (fn_qos)D("SocketSetQoS");

    p_derive_screen = (fn_derive_screen)D("AirPlay_DeriveAESKeySHA512ForScreen");
    p_streamkeys = (fn_streamkeys)D("simGetStreamSecurityKeys");
    p_derive_sim = (fn_derive_sim)D("simAirPlayDeriveAESKeySHA512");
    p_uuidget = (fn_uuidget)D("UUIDGet");

    p_cc_init = (fn_cc_init)D("chacha20_poly1305_init_64x64");
    p_cc_aad = (fn_cc_aad)D("chacha20_poly1305_add_aad");
    p_cc_dec = (fn_cc_dec)D("chacha20_poly1305_decrypt");
    p_cc_ver = (fn_cc_ver)D("chacha20_poly1305_verify");
    p_aes_init = (fn_aes_init)D("AES_CTR_Init");
    p_aes_upd = (fn_aes_upd)D("AES_CTR_Update");

    p_http_msg_new = (fn_http_msg_new)D("HTTPMessageCreate");
    p_http_req_init = (fn_http_req_init)D("HTTPHeader_InitRequest");
    p_http_addf = (fn_http_addf)D("HTTPHeader_AddFieldF");
    p_http_setbody = (fn_http_setbody)D("HTTPMessageSetBodyPtr");
    p_http_send = (fn_http_send)D("HTTPClientSendMessage");

    p_sem_new = (fn_sem_new)D("dispatch_semaphore_create");
    p_sem_wait = (fn_sem_wait)D("dispatch_semaphore_wait");
    p_sem_signal = (fn_sem_signal)D("dispatch_semaphore_signal");

    p_dict_kcb = D("kCFLDictionaryKeyCallBacksCFLTypes");
    p_dict_vcb = D("kCFLDictionaryValueCallBacksCFLTypes");
    p_arr_cb = D("kCFLArrayCallBacksCFLTypes");
    p_gairplayclient = D("gAirPlayClient");
    p_gpeeraddr = D("gPeerAddr");
    p_sessionaeskey = D("sessionAesKey");
    p_pairverifyhk = D("pairVerifySessionHomeKit");
    p_httpcseq = D("g_http_cseq");

    return p_cfstr && p_dict_new && p_dict_copy && p_dict_get && p_dict_get_typed &&
           p_dict_get_i64 && p_dict_set_i64 && p_dict_set_val && p_dict_set_cstr &&
           p_arr_count && p_arr_at && p_arr_append && p_arr_copy && p_arr_new && p_arr_ensure &&
           p_arr_typeid && p_dict_typeid && p_get_typeid && p_release && p_retain &&
           p_equal && p_plist_new && p_plist_read && p_sendcmd && p_serversock &&
           p_sockaddr_copy && p_sockaddr_setport && p_sockaddr_size && p_qos &&
           p_derive_screen && p_streamkeys && p_derive_sim && p_uuidget &&
           p_cc_init && p_cc_aad && p_cc_dec && p_cc_ver && p_aes_init && p_aes_upd &&
           p_http_msg_new && p_http_req_init && p_http_addf && p_http_setbody &&
           p_http_send && p_sem_new && p_sem_wait && p_sem_signal &&
           p_dict_kcb && p_dict_vcb && p_arr_cb && p_gairplayclient && p_gpeeraddr &&
           p_sessionaeskey && p_pairverifyhk && p_httpcseq;
}

static int ensure_ready(void) {
    int i;
    if (g_ready) return 1;
    for (i = 0; i < 20 && !g_ready; i++) {
        if (resolve_all()) g_ready = 1;
        else usleep(100 * 1000);
    }
    return g_ready;
}

static void *resolver_thread(void *arg) {
    (void)arg;
    int i;
    for (i = 0; i < 300 && !g_ready; i++) {
        if (resolve_all()) {
            g_ready = 1;
            logmsg("symbols resolved after %d tries", i + 1);
            return NULL;
        }
        usleep(200 * 1000);
    }
    logmsg("FATAL: could not resolve all symbols");
    return NULL;
}

/* ------------------------------------------------------------------ */
/* CF helpers (only call after g_ready)                               */
/* ------------------------------------------------------------------ */
static void *mkstr(const char *s) { return p_cfstr(0, s, UTF8); }

static void ensure_keys(void) {
    if (g_keys_done) return;
    pthread_mutex_lock(&g_keys_mu);
    if (!g_keys_done) {
        K_STREAMS = mkstr("streams");
        K_TYPE = mkstr("type");
        K_DATAPORT = mkstr("dataPort");
        K_CONNID = mkstr("streamConnectionID");
        K_UUID = mkstr("uuid");
        K_LATENCY = mkstr("latencyMs");
        K_FEATURES = mkstr("features");
        K_ENABLED = mkstr("enabledFeatures");
        K_EXTENDED = mkstr("extendedFeatures");
        K_ALT = mkstr("altScreen");
        K_VIEW = mkstr("viewAreas");
        K_SHOWUI = mkstr("showUI");
        K_FORCEKF = mkstr("forceKeyFrame");
        K_PARAMS = mkstr("params");
        K_URL = mkstr("url");
        K_DISPLAYS = mkstr("displays");
        S_ALT = mkstr("altScreen");
        S_VIEW = mkstr("viewAreas");
        g_keys_done = 1;
    }
    pthread_mutex_unlock(&g_keys_mu);
}

static void dict_add_str_array(void *dict, void *key, void *s1, void *s2) {
    void *cur = p_dict_get(dict, key);
    void *arr = NULL;
    if (cur && p_get_typeid(cur) == p_arr_typeid())
        arr = p_arr_copy(0, 0, cur);
    long i;
    int have1 = 0, have2 = 0;
    if (arr) {
        long n = p_arr_count(arr);
        for (i = 0; i < n; i++) {
            void *e = p_arr_at(arr, i);
            if (e && p_equal(e, s1)) have1 = 1;
            if (e && p_equal(e, s2)) have2 = 1;
        }
    }
    if (!have1 && p_arr_ensure(&arr, s1) != 0) return;
    if (!have2 && p_arr_ensure(&arr, s2) != 0) return;
    p_dict_set_val(dict, key, arr);
    p_release(arr);
}

static int has_key(void *dict, void *key) { return p_dict_get(dict, key) != NULL; }

static int keys_ok(void) {
    return K_STREAMS && K_TYPE && K_DATAPORT && K_CONNID && K_UUID && K_LATENCY &&
           K_FEATURES && K_ENABLED && K_EXTENDED && K_ALT && K_VIEW &&
           K_SHOWUI && K_FORCEKF && K_PARAMS && K_URL && K_DISPLAYS && S_ALT && S_VIEW;
}

/* ------------------------------------------------------------------ */
/* phone -> dongle sink                                               */
/* ------------------------------------------------------------------ */
#define MAX_BODY 4000000u

static int has_idr(const unsigned char *b, unsigned len) {
    unsigned p = 0;
    while (p + 5 <= len) {
        unsigned n = ((unsigned)b[p] << 24) | ((unsigned)b[p + 1] << 16) |
                     ((unsigned)b[p + 2] << 8) | b[p + 3];
        if ((b[p + 4] & 0x1f) == 5) return 1;
        if (n == 0 || p + 4 + n > len) break;
        p += 4 + n;
    }
    return 0;
}

static int readn(int fd, void *buf, int n) {
    char *p = (char *)buf;
    int got = 0;
    while (got < n) {
        ssize_t r = read(fd, p + got, n - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        got += (int)r;
    }
    return 0;
}

static int writeall(int fd, const void *buf, int n) {
    const char *p = (const char *)buf;
    while (n > 0) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        p += w;
        n -= (int)w;
    }
    return 0;
}

static void send_phone_cmd(const char *type, int with_url) {
    void *req, *params;
    if (!g_session || !p_dict_new || !keys_ok()) return;
    req = p_dict_new(0, 0, p_dict_kcb, p_dict_vcb);
    params = p_dict_new(0, 0, p_dict_kcb, p_dict_vcb);
    if (!req || !params) {
        if (req) p_release(req);
        if (params) p_release(params);
        return;
    }
    p_dict_set_cstr(req, K_TYPE, type, -1);
    p_dict_set_cstr(params, K_UUID, CLUSTER_UUID, -1);
    if (with_url) p_dict_set_cstr(params, K_URL, CLUSTER_MAP_URL, -1);
    p_dict_set_val(req, K_PARAMS, params);
    p_release(params);
    p_sendcmd(g_session, req, 0, 0);
    p_release(req);
}

/* ------------------------------------------------------------------ */
/* car side: second 111 stream towards the car's AirPlay receiver     */
/* ------------------------------------------------------------------ */
struct car_ctx {
    int fd;
    int aes_ready;
    int key_ready;
    pthread_mutex_t mu;
    unsigned char aes[0x120] __attribute__((aligned(8)));
};

static struct car_ctx * volatile g_car;
static pthread_mutex_t g_car_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_car_started;
static void *g_car_sem;
static volatile int g_car_port;
static volatile int g_car_replied;

static int send_to_car(int type, unsigned char *body, unsigned len) {
    unsigned char hdr[128];
    int rc = -1;
    struct car_ctx *c;
    pthread_mutex_lock(&g_car_lock);
    c = g_car;
    if (!c) { pthread_mutex_unlock(&g_car_lock); return -1; }
    pthread_mutex_lock(&c->mu);
    pthread_mutex_unlock(&g_car_lock);

    memset(hdr, 0, sizeof hdr);
    *(unsigned *)hdr = len;
    hdr[4] = (unsigned char)type;
    if (type == 1) {
        *(float *)(hdr + 0x10) = (float)CLUSTER_W;
        *(float *)(hdr + 0x14) = (float)CLUSTER_H;
        *(float *)(hdr + 0x28) = (float)CLUSTER_W;
        *(float *)(hdr + 0x2c) = (float)CLUSTER_H;
    }
    if (type == 0 && c->aes_ready && len)
        p_aes_upd(c->aes, body, (int)len, body);

    rc = writeall(c->fd, hdr, 128);
    if (rc == 0 && len) rc = writeall(c->fd, body, (int)len);
    pthread_mutex_unlock(&c->mu);
    return rc;
}

static void car_response_cb(void *msg) {
    int len = *(int *)((char *)msg + 0x4a0);
    void *body = *(void **)((char *)msg + 0x49c);
    int err = 0;
    void *d;
    if (!p_plist_read || len <= 0 || !body) {
        logmsg("car: response cb len=%d body=%p", len, body);
        return;
    }
    d = p_plist_read(body, len, &err);
    if (!d || err != 0) {
        logmsg("car: plist parse failed err=%d(%p)", err, d);
        if (d) p_release(d);
        return;
    }
    if (p_get_typeid(d) != p_dict_typeid()) {
        logmsg("car: response is not a dict (typeid=%lx)", p_get_typeid(d));
        p_release(d);
        return;
    }
    {
        void *streams = p_dict_get_typed(d, K_STREAMS, p_arr_typeid(), &err);
        if (streams) {
            long n = p_arr_count(streams), i;
            logmsg("car: SETUP response streams=%ld", n);
            for (i = 0; i < n; i++) {
                void *sd = p_arr_at(streams, i);
                int64_t ty;
                if (!sd) continue;
                ty = p_dict_get_i64(sd, K_TYPE, NULL);
                if (ty == ALT_SCREEN_TYPE) {
                    int dp = (int)p_dict_get_i64(sd, K_DATAPORT, NULL);
                    g_car_port = dp;
                    g_car_replied = 1;
                    logmsg("car: cluster dataPort=%d", dp);
                    if (g_car_sem) p_sem_signal(g_car_sem);
                    break;
                }
            }
        } else {
            logmsg("car: no streams array in SETUP response");
        }
    }
    p_release(d);
}

static int peer_sane(const void *sa) {
    unsigned short fam = *(const unsigned short *)sa;
    return fam == 2 || fam == 10;
}

static void *car_setup_thread(void *arg) {
    (void)arg;
    void *client;
    void *msg = NULL;
    void *req = NULL, *entry = NULL, *arr = NULL, *body = NULL;
    int bodylen = 0, rc, i;
    int connid_lo, connid_hi;
    unsigned long long connid;
    unsigned char u[16];
    char cseq[16];
    char sa[160];
    int fd = -1, one = 1;
    struct car_ctx *c = NULL;
    unsigned char keymat[64], ivmat[64];

    if (!p_pairverifyhk || *(void **)p_pairverifyhk != NULL) {
        logmsg("car: pairVerifySessionHomeKit != NULL -> car expects ChaCha; "
               "this build only encrypts AES-CTR for the car");
        /* Still try the AES path: on this Audi the car session is non-HomeKit
         * in the wired/known-good setup. */
    }
    if (!p_sessionaeskey) { logmsg("car: no sessionAesKey symbol"); return NULL; }

    /* the car session may not be up the instant the phone connects */
    for (i = 0; i < 50; i++) {
        client = p_gairplayclient ? *(void **)p_gairplayclient : NULL;
        if (client && p_gpeeraddr && peer_sane(p_gpeeraddr)) break;
        usleep(100 * 1000);
    }
    client = p_gairplayclient ? *(void **)p_gairplayclient : NULL;
    if (!client) { logmsg("car: gAirPlayClient NULL"); return NULL; }
    if (!p_gpeeraddr || !peer_sane(p_gpeeraddr)) {
        logmsg("car: gPeerAddr invalid fam=%u",
               p_gpeeraddr ? *(unsigned short *)p_gpeeraddr : 0);
        return NULL;
    }

    if (p_http_msg_new(&msg) != 0 || !msg) {
        logmsg("car: HTTPMessageCreate failed");
        return NULL;
    }
    rc = p_http_req_init((char *)msg + 0x10, "SETUP", "/NoUse", "RTSP/1.0");
    if (rc != 0) {
        logmsg("car: HTTPHeader_InitRequest rc=%d", rc);
        p_release(msg);
        return NULL;
    }
    i = p_httpcseq ? __sync_add_and_fetch((int *)p_httpcseq, 1) : 1;
    snprintf(cseq, sizeof cseq, "%d", i);
    p_http_addf((char *)msg + 0x10, "CSeq", "%s", cseq);

    req = p_dict_new(0, 0, p_dict_kcb, p_dict_vcb);
    entry = p_dict_new(0, 0, p_dict_kcb, p_dict_vcb);
    if (!req || !entry) { logmsg("car: dict alloc failed"); goto fail; }

    p_uuidget(u);
    connid_hi = (int)(((unsigned)u[0] << 24) | ((unsigned)u[1] << 16) |
                      ((unsigned)u[2] << 8) | (unsigned)u[3]);
    connid_lo = (int)(((unsigned)u[4] << 24) | ((unsigned)u[5] << 16) |
                      ((unsigned)u[6] << 8) | (unsigned)u[7]);
    connid = ((unsigned long long)(unsigned)connid_hi << 32) | (unsigned)connid_lo;

    p_dict_set_i64(entry, K_CONNID, (int64_t)connid);
    p_dict_set_i64(entry, K_TYPE, ALT_SCREEN_TYPE);
    p_dict_set_cstr(entry, K_UUID, CLUSTER_UUID, -1);
    p_dict_set_i64(entry, K_LATENCY, 25);
    rc = p_arr_ensure(&arr, entry);
    if (rc != 0 || !arr) { logmsg("car: array ensure rc=%d arr=%p", rc, arr); goto fail; }
    p_dict_set_val(req, K_STREAMS, arr);

    body = p_plist_new(req, &bodylen, 0);
    if (!body || bodylen <= 0) { logmsg("car: plist create failed len=%d", bodylen); goto fail; }
    rc = p_http_setbody(msg, "application/x-apple-binary-plist", body, bodylen);
    if (rc != 0) { logmsg("car: set body rc=%d", rc); goto fail; }

    *(void **)((char *)msg + 0x904) = (void *)car_response_cb;
    *(int *)((char *)msg + 0x8f4) = 0;
    *(int *)((char *)msg + 0x8f8) = 0;
    *(void **)((char *)msg + 0x8fc) = (void *)&g_car_replied;

    g_car_sem = p_sem_new(0);
    g_car_port = 0;
    g_car_replied = 0;
    logmsg("car: sending SETUP type 111 connid=%08x%08x", (unsigned)connid_hi, (unsigned)connid_lo);
    rc = p_http_send(client, msg);
    logmsg("car: HTTPClientSendMessage rc=%d", rc);
    if (rc == 0 && g_car_sem) {
        rc = p_sem_wait(g_car_sem, 10ull * 1000 * 1000 * 1000);
        logmsg("car: sem wait rc=%d replied=%d port=%d", rc, g_car_replied, g_car_port);
    }
    if (g_car_port <= 0) { logmsg("car: no dataPort; aborting cluster forward"); goto fail; }

    memset(sa, 0, sizeof sa);
    p_sockaddr_copy(p_gpeeraddr, sa);
    if (!peer_sane(sa)) { logmsg("car: peer copy invalid"); goto fail; }
    fd = socket(*(unsigned short *)sa, SOCK_STREAM, 0);
    if (fd < 0) { logmsg("car: socket failed errno=%d", errno); goto fail; }
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
    p_qos(fd, 0xc);
    p_sockaddr_setport(sa, g_car_port);
    {
        int slen = p_sockaddr_size(sa);
        int ok = 0, tries = 21;
        while (tries-- > 0) {
            if (connect(fd, (struct sockaddr *)sa, slen) == 0) { ok = 1; break; }
            usleep(100 * 1000);
        }
        if (!ok) { logmsg("car: connect failed errno=%d port=%d", errno, g_car_port); goto fail; }
    }
    logmsg("car: connected port=%d", g_car_port);

    {
        char ks[48], is[48];
        snprintf(ks, sizeof ks, "AirPlayStreamKey%llu", connid);
        snprintf(is, sizeof is, "AirPlayStreamIV%llu", connid);
        memset(keymat, 0, sizeof keymat);
        memset(ivmat, 0, sizeof ivmat);
        logmsg("car: sessionAesKey %02x%02x%02x%02x...", ((unsigned char *)p_sessionaeskey)[0],
           ((unsigned char *)p_sessionaeskey)[1], ((unsigned char *)p_sessionaeskey)[2],
           ((unsigned char *)p_sessionaeskey)[3]);
    p_derive_sim(p_sessionaeskey, 0x10, ks, (int)strlen(ks), is, (int)strlen(is),
                     keymat, ivmat);
    }

    c = (struct car_ctx *)calloc(1, sizeof *c);
    if (!c) { logmsg("car: ctx alloc failed"); goto fail; }
    c->fd = fd;
    fd = -1;
    pthread_mutex_init(&c->mu, NULL);
    p_aes_init(c->aes, keymat, ivmat);
    c->aes_ready = 1;
    c->key_ready = 1;
    pthread_mutex_lock(&g_car_lock);
    g_car = c;
    pthread_mutex_unlock(&g_car_lock);
    __sync_synchronize();
    logmsg("car: cluster forward READY (fd=%d)", c->fd);

    /* ownership transferred */
    c = NULL;
    if (arr) p_release(arr);
    if (entry) p_release(entry);
    if (req) p_release(req);
    if (msg) p_release(msg);
    return NULL;

fail:
    if (fd >= 0) close(fd);
    if (c) { pthread_mutex_destroy(&c->mu); free(c); }
    if (arr) p_release(arr);
    if (entry) p_release(entry);
    if (req) p_release(req);
    if (msg) p_release(msg);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* phone sink: accept 111, decrypt, cache avcC, forward               */
/* ------------------------------------------------------------------ */
static void *sink_thread(void *arg) {
    int srv = (int)(intptr_t)arg;
    int c, rc;
    unsigned char hdr[128];
    unsigned char *body = NULL, *cfg = NULL;
    int bodycap = 0, cfg_len = 0, cfg_sent = 0, got_idr = 0, wait_idr = 0;
    void *pvs;
    int chacha = 0, dec_ready = 0;
    unsigned char dctx[0x120] __attribute__((aligned(8)));
    unsigned char cctx[0x200] __attribute__((aligned(8)));
    unsigned char cckey[32], ccnonce[8];
    long frames = 0, pushed = 0;

    logmsg("sink: listening");
    c = accept(srv, NULL, NULL);
    close(srv);
    if (c < 0) { logmsg("sink: accept failed errno=%d", errno); return NULL; }
    logmsg("sink: iPhone connected (111)");
    send_phone_cmd("showUI", 1);

    pvs = g_session ? *(void **)((char *)g_session + SESS_PAIRVERIFY) : NULL;
    logmsg("sink: session=%p pairVerify=%p conn111=%08x%08x", g_session, pvs,
           (unsigned)(g_conn111 >> 32), (unsigned)g_conn111);
    memset(ccnonce, 0, sizeof ccnonce);
    if (pvs && g_have111 && g_conn111) {
        rc = p_streamkeys(pvs, 0x20, (unsigned)(g_conn111 & 0xffffffffu),
                          (unsigned)(g_conn111 >> 32), NULL, 0, 0x20, cckey);
        logmsg("sink: ChaCha stream keys rc=%d", rc);
        if (rc == 0) { chacha = 1; dec_ready = 1; }
    } else if (g_have111 && g_session && g_conn111) {
        unsigned char key[16], iv[16];
        p_derive_screen((char *)g_session + SESS_AESKEY, 0x10,
                        (unsigned)(g_conn111 & 0xffffffffu),
                        (unsigned)(g_conn111 >> 32), key, iv);
        p_aes_init(dctx, key, iv);
        dec_ready = 1;
        logmsg("sink: AES-CTR stream keys ready");
    } else {
        logmsg("sink: no streamConnectionID, cannot decrypt");
    }

    for (;;) {
        unsigned bl;
        int ft;
        if (readn(c, hdr, 128) != 0) break;
        bl = *(unsigned *)hdr;
        ft = hdr[4];
        if (bl > MAX_BODY) { logmsg("sink: bad body len %u", bl); break; }
        frames++;
        if (frames == 1) logmsg("sink: first frame opcode=%d len=%u", ft, bl);
        if (bl == 0) continue;
        if ((int)bl > bodycap) {
            free(body);
            body = (unsigned char *)malloc(bl + 16);
            if (!body) { logmsg("sink: malloc failed"); break; }
            bodycap = bl;
        }
        if (readn(c, body, bl) != 0) break;

        if (ft == 0) {
            if (chacha) {
                int err = 0, n;
                if (bl < 16) continue;
                p_cc_init(cctx, cckey, ccnonce);
                p_cc_aad(cctx, hdr, 128);
                n = p_cc_dec(cctx, body, (int)bl - 16, body);
                n += p_cc_ver(cctx, body + n, body + bl - 16, &err);
                if (err != 0 || n != (int)bl - 16) {
                    if (frames < 8) logmsg("sink: chacha verify err=%d n=%d", err, n);
                    continue;
                }
                {
                    int k;
                    for (k = 0; k < 8 && ++ccnonce[k] == 0; k++) {}
                }
                bl -= 16;
            } else if (dec_ready) {
                p_aes_upd(dctx, body, (int)bl, body);
            } else {
                continue;
            }

            if (!g_car) {
                /* cluster adapter not ready yet; wait for it, then ask for IDR */
                if (frames == 2) logmsg("sink: video while car ctx not ready");
                continue;
            }
            if (!cfg_sent && cfg) {
                if (send_to_car(1, cfg, cfg_len) == 0) {
                    cfg_sent = 1;
                    got_idr = 0;
                    wait_idr = 0;
                    logmsg("sink: avcC sent late (%d)", cfg_len);
                }
            }
            if (!got_idr && has_idr(body, bl)) {
                got_idr = 1;
                logmsg("sink: IDR after %d video frames", wait_idr);
            }
            if (!got_idr) {
                if ((wait_idr++ % 120) == 0) send_phone_cmd("forceKeyFrame", 0);
                continue;
            }
            if (send_to_car(0, body, bl) == 0) pushed++;
            if ((frames % 300) == 0)
                logmsg("sink: frames=%ld pushed=%ld", frames, pushed);
        } else if (ft == 1) {
            free(cfg);
            cfg = (unsigned char *)malloc(bl);
            if (cfg) {
                memcpy(cfg, body, bl);
                cfg_len = (int)bl;
                cfg_sent = 0;
                logmsg("sink: avcC config %u bytes (car=%s)", bl, g_car ? "ready" : "wait");
                if (g_car && send_to_car(1, cfg, cfg_len) == 0) {
                    cfg_sent = 1;
                    got_idr = 0;
                    wait_idr = 0;
                }
            }
        }
    }
    logmsg("sink: stream closed frames=%ld pushed=%ld", frames, pushed);
    free(body);
    free(cfg);
    close(c);
    return NULL;
}

static int open_sink(void *session) {
    int family = *(unsigned short *)((char *)session + SESS_FAMILY);
    int port = 0, fd = -1, rc;
    pthread_t t;
    rc = p_serversock(family, 1, 6, 0, &port, 0xffffffffu, &fd);
    if (rc != 0 || fd < 0) {
        logmsg("sink: ServerSocketOpen rc=%d fd=%d", rc, fd);
        return 0;
    }
    {
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl != -1) fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
    }
    if (pthread_create(&t, NULL, sink_thread, (void *)(intptr_t)fd) != 0) {
        close(fd);
        return 0;
    }
    pthread_detach(t);
    return port;
}

/* ------------------------------------------------------------------ */
/* response helpers                                                   */
/* ------------------------------------------------------------------ */
static void add_111_to_response(void *resp, int port) {
    void *streams = p_dict_get_typed(resp, K_STREAMS, p_arr_typeid(), NULL);
    void *entry = NULL;
    if (streams) {
        long n = p_arr_count(streams);
        if (n > 0) {
            void *e0 = p_arr_at(streams, 0);
            if (e0) entry = p_dict_copy(0, 0, e0);
        }
    }
    if (!entry) entry = p_dict_new(0, 0, p_dict_kcb, p_dict_vcb);
    if (!entry) { logmsg("resp: entry alloc failed"); return; }
    p_dict_set_i64(entry, K_TYPE, ALT_SCREEN_TYPE);
    p_dict_set_i64(entry, K_DATAPORT, port);
    if (streams) {
        p_arr_append(streams, entry);
    } else {
        void *arr = NULL;
        if (p_arr_ensure(&arr, entry) == 0 && arr) {
            p_dict_set_val(resp, K_STREAMS, arr);
            p_release(arr);
        }
    }
    p_release(entry);
    logmsg("resp: added stream 111 dataPort=%d", port);
}

/* interposed symbol: libAirPlay's SETUP entry point */
int AirPlayReceiverSessionSetup(void *session, void *req, void **resp) {
    int rc, had111 = 0, is_control = 0;
    void *streams = NULL, *keep = NULL, *req2 = NULL;
    unsigned long long connid = 0;

    if (!p_setup_real)
        p_setup_real = (fn_setup)dlsym(RTLD_NEXT, "AirPlayReceiverSessionSetup");
    if (!ensure_ready() || !req || !p_setup_real)
        return p_setup_real ? p_setup_real(session, req, resp) : -1;

    ensure_keys();
    g_session = session;

    if (has_key(req, K_FEATURES)) {
        is_control = 1;
        logmsg("setup: control SETUP (features proposal)");
    }

    streams = p_dict_get_typed(req, K_STREAMS, p_arr_typeid(), NULL);
    logmsg("setup: request streams=%ld control=%d", streams ? p_arr_count(streams) : -1, is_control);
    if (streams) {
        long n = p_arr_count(streams), i;
        for (i = 0; i < n; i++) {
            void *sd = p_arr_at(streams, i);
            int64_t ty;
            if (!sd || p_get_typeid(sd) != p_dict_typeid()) continue;
            ty = p_dict_get_i64(sd, K_TYPE, NULL);
            if (ty == ALT_SCREEN_TYPE) {
                had111 = 1;
                connid = (unsigned long long)p_dict_get_i64(sd, K_CONNID, NULL);
                g_conn111 = connid;
                g_have111 = 1;
                logmsg("setup: phone offered 111 connID=%08x%08x",
                       (unsigned)(connid >> 32), (unsigned)connid);
            } else {
                if (p_arr_ensure(&keep, sd) != 0) { /* keep going */ }
            }
        }
        if (had111) {
            req2 = p_dict_copy(0, 0, req);
            if (req2) {
                if (!keep) {
                    /* all streams were 111: use an empty mutable array */
                    keep = p_arr_new(0, 0, p_arr_cb);
                    if (!keep) {
                        p_release(req2);
                        req2 = NULL;
                    }
                }
                if (req2 && keep) { p_dict_set_val(req2, K_STREAMS, keep); }
            }
        }
    }

    rc = p_setup_real(session, req2 ? req2 : req, resp);
    if (req2) p_release(req2);
    if (keep) p_release(keep);
    logmsg("setup: rc=%d control=%d had111=%d resp=%p", rc, is_control, had111, resp ? *resp : NULL);
    if (rc != 0 || !resp || !*resp) return rc;

    if (is_control) {
        if (S_ALT && S_VIEW) {
            dict_add_str_array(*resp, K_ENABLED, S_ALT, S_VIEW);
            logmsg("setup: response enabledFeatures += altScreen,viewAreas");
        }
    }

    if (had111) {
        int port = open_sink(session);
        if (port > 0) {
            add_111_to_response(*resp, port);
            {
                void *rs = p_dict_get_typed(*resp, K_STREAMS, p_arr_typeid(), NULL);
                logmsg("setup: response streams=%ld", rs ? p_arr_count(rs) : -1);
            }
            if (!g_car_started) {
                pthread_t t;
                g_car_started = 1;
                if (pthread_create(&t, NULL, car_setup_thread, NULL) == 0)
                    pthread_detach(t);
                else
                    logmsg("car: thread create failed");
            }
        } else {
            logmsg("setup: could not open 111 sink; response left without 111");
        }
    }
    return rc;
}

/* /info builder: guarantee extendedFeatures has altScreen/viewAreas */
void *AirPlayCopyServerInfo(void *server, int arg, void **out) {
    void *info;
    if (!p_serverinfo_real)
        p_serverinfo_real = (fn_serverinfo)dlsym(RTLD_NEXT, "AirPlayCopyServerInfo");
    if (!p_serverinfo_real) return NULL;
    info = p_serverinfo_real(server, arg, out);
    if (!info || !ensure_ready()) return info;
    ensure_keys();
    if (!p_get_typeid || p_get_typeid(info) != p_dict_typeid()) return info;
    if (S_ALT && S_VIEW) {
        dict_add_str_array(info, K_EXTENDED, S_ALT, S_VIEW);
        logmsg("info: extendedFeatures += altScreen,viewAreas");
    }
    {
        void *displays = p_dict_get_typed(info, K_DISPLAYS, p_arr_typeid(), NULL);
        if (displays) logmsg("info: displays count=%ld", p_arr_count(displays));
        else logmsg("info: NO displays array");
    }
    return info;
}

/* ------------------------------------------------------------------ */
/* constructor                                                        */
/* ------------------------------------------------------------------ */
__attribute__((constructor)) static void hook_init(void) {
    pthread_t t;
    logmsg("loaded (pid=%d)", (int)getpid());
    if (pthread_create(&t, NULL, resolver_thread, NULL) == 0)
        pthread_detach(t);
    else
        logmsg("resolver thread create failed");
}
