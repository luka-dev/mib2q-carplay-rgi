/* Host ASan/UBSan runtime contract test for hook/wireless/iap_channel.c:
 * Exercises the FULL production runtime (not PARSER_ONLY) against a strict
 * CFLite mock that aborts on raw C-string keys in CFDictionarySetCString
 * (reproducing pinned MU1316 libairplay.so 0x56b2c..0x56b88 ABI!).
 *
 * Verifies:
 *   1. Control SETUP merges "iAPChannel" into enabledFeatures and starts worker.
 *   2. Stream SETUP type 130 binds a PF-allowed fixed port (6200/6100/5010).
 *   3. disableBluetooth is SUPPRESSED before proven bidirectional traffic.
 *   4. RTSP RECORD triggers loopback relay connect to daemon.
 *   5. Outbound iAPSendMessage uses a real CFStringRef key for "type" and
 *      delivers exact bytes + triggers completion callback.
 *   6. DataStream 130 TCP encrypted 'comm' frame relays to daemon AND closing
 *      DataStream 130 does NOT kill the worker or iAPSendMessage relay.
 *   7. disableBluetooth is ALLOWED once active + daemon + tx_ok + rx_cnt hold and the
 *      hold after RECORD is over.
 *   8. Clean teardown joins worker without leaks or double-close. */
#define _POSIX_C_SOURCE 200809L
#include "../hook/wireless/iap_channel.h"

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* ── Strict tagged CFLite mock ────────────────────────────────────────────── */
#define CF_MAGIC 0x43464C31u
enum { CF_T_STR = 1, CF_T_DICT = 2, CF_T_ARR = 3, CF_T_DATA = 4, CF_T_NUM = 5, CF_T_SESS = 6 };

struct cf_obj {
    uint32_t magic;
    uint32_t tid;
    int refcnt;
    char *str;
    uint8_t *data;
    int data_len;
    int64_t num;
    struct { struct cf_obj *k, *v; } kv[16];
    int kv_n;
    struct cf_obj *items[16];
    int arr_n;
};

static struct cf_obj *cf_alloc(uint32_t tid)
{
    struct cf_obj *o = (struct cf_obj *)calloc(1, sizeof(*o));
    assert(o != NULL);
    o->magic = CF_MAGIC;
    o->tid = tid;
    o->refcnt = 1;
    return o;
}

static struct cf_obj *cf_check(const void *p)
{
    assert(p != NULL);
    struct cf_obj *o = (struct cf_obj *)p;
    assert(o->magic == CF_MAGIC && "raw non-CF pointer passed to CFLite API!");
    assert(o->refcnt > 0);
    return o;
}

int kCFLDictionaryKeyCallBacksCFLTypes = 1;
int kCFLDictionaryValueCallBacksCFLTypes = 2;
int kCFLArrayCallBacksCFLTypes = 3;

void *CFRetain(const void *p) { struct cf_obj *o = cf_check(p); o->refcnt++; return o; }
void CFRelease(const void *p)
{
    struct cf_obj *o = cf_check(p);
    if (--o->refcnt > 0) return;
    for (int i = 0; i < o->kv_n; ++i) { CFRelease(o->kv[i].k); CFRelease(o->kv[i].v); }
    for (int i = 0; i < o->arr_n; ++i) CFRelease(o->items[i]);
    free(o->str);
    free(o->data);
    o->magic = 0xDEADBEEFu;
    free(o);
}
uint32_t CFGetTypeID(const void *p) { return cf_check(p)->tid; }
uint32_t CFDictionaryGetTypeID(void) { return CF_T_DICT; }
uint32_t CFArrayGetTypeID(void) { return CF_T_ARR; }
uint32_t CFDataGetTypeID(void) { return CF_T_DATA; }

void *CFStringCreateWithCString(void *a, const char *s, unsigned enc)
{
    (void)a; (void)enc;
    struct cf_obj *o = cf_alloc(CF_T_STR);
    o->str = strdup(s);
    return o;
}
uint8_t CFStringGetCString(const void *p, char *buf, int cap, unsigned enc)
{
    (void)enc;
    struct cf_obj *o = cf_check(p);
    assert(o->tid == CF_T_STR);
    if (cap <= 0 || strlen(o->str) + 1 > (size_t)cap) return 0;
    strcpy(buf, o->str);
    return 1;
}
uint8_t CFEqual(const void *a, const void *b)
{
    struct cf_obj *oa = cf_check(a), *ob = cf_check(b);
    if (oa->tid != ob->tid) return 0;
    if (oa->tid == CF_T_STR) return strcmp(oa->str, ob->str) == 0 ? 1 : 0;
    return oa == ob ? 1 : 0;
}
void *CFDictionaryCreateMutable(void *a, int c, const void *k, const void *v)
{
    (void)a; (void)c; (void)k; (void)v;
    return cf_alloc(CF_T_DICT);
}
void *CFDictionaryGetValue(const void *d, const void *k)
{
    struct cf_obj *od = cf_check(d), *ok = cf_check(k);
    assert(od->tid == CF_T_DICT);
    for (int i = 0; i < od->kv_n; ++i)
        if (CFEqual(od->kv[i].k, ok)) return od->kv[i].v;
    return NULL;
}
void CFDictionarySetValue(void *d, const void *k, const void *v)
{
    struct cf_obj *od = cf_check(d), *ok = cf_check(k), *ov = cf_check(v);
    assert(od->tid == CF_T_DICT);
    for (int i = 0; i < od->kv_n; ++i) {
        if (CFEqual(od->kv[i].k, ok)) {
            CFRelease(od->kv[i].v);
            od->kv[i].v = (struct cf_obj *)CFRetain(ov);
            return;
        }
    }
    assert(od->kv_n < 16);
    od->kv[od->kv_n].k = (struct cf_obj *)CFRetain(ok);
    od->kv[od->kv_n].v = (struct cf_obj *)CFRetain(ov);
    od->kv_n++;
}
int64_t CFDictionaryGetInt64(const void *d, const void *k, int *err)
{
    struct cf_obj *v = (struct cf_obj *)CFDictionaryGetValue(d, k);
    if (!v || v->tid != CF_T_NUM) { if (err) *err = -6727; return 0; }
    if (err) *err = 0;
    return v->num;
}
int CFDictionarySetInt64(void *d, const void *k, int64_t n)
{
    struct cf_obj *v = cf_alloc(CF_T_NUM);
    v->num = n;
    CFDictionarySetValue(d, k, v);
    CFRelease(v);
    return 0;
}
int CFDictionarySetCString(void *d, const void *k, const char *cstr, size_t len)
{
    /* STRICT MU1316 ABI CHECK: key MUST be a valid CFStringRef! */
    struct cf_obj *ok = cf_check(k);
    assert(ok->tid == CF_T_STR && "CFDictionarySetCString key must be CFStringRef!");
    char tmp[128];
    assert(len < sizeof(tmp));
    memcpy(tmp, cstr, len);
    tmp[len] = '\0';
    void *val = CFStringCreateWithCString(NULL, tmp, 0x08000100);
    CFDictionarySetValue(d, ok, val);
    CFRelease(val);
    return 0;
}
void *CFArrayCreateMutable(void *a, int c, const void *cb)
{
    (void)a; (void)c; (void)cb;
    return cf_alloc(CF_T_ARR);
}
int CFArrayGetCount(const void *a) { struct cf_obj *o = cf_check(a); assert(o->tid == CF_T_ARR); return o->arr_n; }
void *CFArrayGetValueAtIndex(const void *a, int i) { struct cf_obj *o = cf_check(a); assert(i >= 0 && i < o->arr_n); return o->items[i]; }
void CFArrayAppendValue(void *a, const void *v)
{
    struct cf_obj *oa = cf_check(a), *ov = cf_check(v);
    assert(oa->tid == CF_T_ARR && oa->arr_n < 16);
    oa->items[oa->arr_n++] = (struct cf_obj *)CFRetain(ov);
}
void *CFDataCreate(void *a, const uint8_t *bytes, int len)
{
    (void)a;
    assert(len >= 0);
    struct cf_obj *o = cf_alloc(CF_T_DATA);
    if (len > 0) {
        o->data = (uint8_t *)malloc((size_t)len);
        assert(o->data != NULL);
        memcpy(o->data, bytes, (size_t)len);
    }
    o->data_len = len;
    return o;
}
const uint8_t *CFDataGetBytePtr(const void *p) { struct cf_obj *o = cf_check(p); assert(o->tid == CF_T_DATA); return o->data; }
int CFDataGetLength(const void *p) { struct cf_obj *o = cf_check(p); assert(o->tid == CF_T_DATA); return o->data_len; }

/* Wireless hook symbols needed by iap_channel.c */
int cp_pair_open(const uint8_t key[32], const uint8_t nonce[8],
                 const void *aad, size_t aad_len,
                 const void *cipher, size_t length,
                 const uint8_t tag[16], void *plain)
{
    (void)key; (void)nonce; (void)aad; (void)aad_len; (void)tag;
    memcpy(plain, cipher, length);
    return 0;
}

static pthread_mutex_t g_test_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_sent_events;
static uint8_t g_last_sent[64];
static size_t g_last_sent_len;

static pthread_t g_http_queue_thread;
static int g_sess_ctrl_calls;
static int g_sess_ctrl_off_thread_calls;
static uint32_t g_sess_ctrl_last_flags;
static char g_sess_ctrl_last_qual[32];
static int64_t g_sess_ctrl_last_param_val;

struct queued_http_job {
    void (*fn)(void *);
    void *ctx;
};
static struct queued_http_job g_http_jobs[16];
static int g_http_job_count;

static int test_async_http_enqueue(void (*fn)(void *), void *ctx)
{
    pthread_mutex_lock(&g_test_lock);
    assert(g_http_job_count < 16);
    g_http_jobs[g_http_job_count].fn = fn;
    g_http_jobs[g_http_job_count].ctx = ctx;
    g_http_job_count++;
    pthread_mutex_unlock(&g_test_lock);
    return 0;
}

static int drain_test_http_queue(void)
{
    assert(pthread_equal(pthread_self(), g_http_queue_thread));
    int ran = 0;
    for (;;) {
        struct queued_http_job job = { NULL, NULL };
        pthread_mutex_lock(&g_test_lock);
        if (g_http_job_count > 0) {
            job = g_http_jobs[0];
            for (int i = 1; i < g_http_job_count; ++i) g_http_jobs[i - 1] = g_http_jobs[i];
            g_http_job_count--;
        }
        pthread_mutex_unlock(&g_test_lock);
        if (!job.fn) break;
        job.fn(job.ctx);
        ran++;
    }
    return ran;
}

int AirPlayReceiverSessionControl(void *session, uint32_t flags, const void *command,
                                  const void *qualifier, const void *params,
                                  void **responseOut)
{
    (void)session;
    (void)responseOut;
    struct cf_obj *oc = cf_check(command);
    assert(oc->tid == CF_T_STR && strcmp(oc->str, "disableBluetooth") == 0);
    const char *qstr = "";
    if (qualifier) {
        struct cf_obj *oq = cf_check(qualifier);
        assert(oq->tid == CF_T_STR);
        qstr = oq->str;
    }
    int64_t pval = -1;
    if (params) {
        cf_check(params);
        void *k = CFStringCreateWithCString(NULL, "tag", 0x08000100);
        pval = CFDictionaryGetInt64(params, k, NULL);
        CFRelease(k);
    }
    pthread_mutex_lock(&g_test_lock);
    g_sess_ctrl_calls++;
    if (!pthread_equal(pthread_self(), g_http_queue_thread)) {
        g_sess_ctrl_off_thread_calls++;
    }
    g_sess_ctrl_last_flags = flags;
    snprintf(g_sess_ctrl_last_qual, sizeof(g_sess_ctrl_last_qual), "%s", qstr);
    g_sess_ctrl_last_param_val = pval;
    pthread_mutex_unlock(&g_test_lock);
    return 0;
}

typedef void (*send_comp_fn)(int, void *, void *);
int AirPlayReceiverSessionSendCommand(void *session, void *cmd, void *comp, void *ctx)
{
    (void)session;
    struct cf_obj *k_type = (struct cf_obj *)CFStringCreateWithCString(NULL, "type", 0x08000100);
    struct cf_obj *k_params = (struct cf_obj *)CFStringCreateWithCString(NULL, "params", 0x08000100);
    struct cf_obj *k_data = (struct cf_obj *)CFStringCreateWithCString(NULL, "data", 0x08000100);
    struct cf_obj *v_type = (struct cf_obj *)CFDictionaryGetValue(cmd, k_type);
    assert(v_type && v_type->tid == CF_T_STR && strcmp(v_type->str, "iAPSendMessage") == 0);
    struct cf_obj *v_params = (struct cf_obj *)CFDictionaryGetValue(cmd, k_params);
    assert(v_params && v_params->tid == CF_T_DICT);
    struct cf_obj *v_data = (struct cf_obj *)CFDictionaryGetValue(v_params, k_data);
    assert(v_data && v_data->tid == CF_T_DATA && v_data->data_len > 0 && v_data->data_len <= 64);

    pthread_mutex_lock(&g_test_lock);
    g_sent_events++;
    g_last_sent_len = (size_t)v_data->data_len;
    memcpy(g_last_sent, v_data->data, g_last_sent_len);
    pthread_mutex_unlock(&g_test_lock);

    CFRelease(k_data);
    CFRelease(k_params);
    CFRelease(k_type);
    if (comp) ((send_comp_fn)comp)(0, NULL, ctx);
    return 0;
}

static int listen_loopback(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    int one = 1;
    assert(setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    assert(bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0);
    assert(listen(fd, 2) == 0);
    return fd;
}

static uint64_t test_now_ms(void)
{
    struct timespec ts;
    assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

int main(void)
{
    assert(setenv("CARPLAY_DIO_OWNER_MODE", "wireless", 1) == 0);
    g_http_queue_thread = pthread_self();
    cp_iap_channel_set_async_http_fn(test_async_http_enqueue);
    int daemon_lfd = listen_loopback((uint16_t)CP_IAP_DAEMON_PORT);
    struct cf_obj *session = cf_alloc(CF_T_SESS);

    /* 1. Control SETUP: phone proposes features=["iAPChannel"]. */
    void *req = CFDictionaryCreateMutable(NULL, 0, NULL, NULL);
    void *resp = CFDictionaryCreateMutable(NULL, 0, NULL, NULL);
    void *feats = CFArrayCreateMutable(NULL, 0, NULL);
    void *tok = CFStringCreateWithCString(NULL, "iAPChannel", 0x08000100);
    void *k_feats = CFStringCreateWithCString(NULL, "features", 0x08000100);
    CFArrayAppendValue(feats, tok);
    CFDictionarySetValue(req, k_feats, feats);
    hook_setup_ctx_t setup = { .session = session, .request = req, .response = resp, .result = 0 };
    cp_iap_channel_on_setup_response(&setup);
    assert(setup.result == 0);
    assert(cp_iap_channel_is_negotiated(session));
    void *k_enab = CFStringCreateWithCString(NULL, "enabledFeatures", 0x08000100);
    void *enab = CFDictionaryGetValue(resp, k_enab);
    assert(enab && CFArrayGetCount(enab) == 1);
    CFRelease(k_enab); CFRelease(k_feats); CFRelease(tok); CFRelease(feats); CFRelease(req); CFRelease(resp);

    /* 2. Stream SETUP type 130: must bind one of PF-allowed fixed ports (6200/6100/5010). */
    uint8_t key[32];
    memset(key, 0x42, sizeof(key));
    assert(cp_iap_channel_stage(session, key, 12345ULL) == 0);
    void *sreq = CFDictionaryCreateMutable(NULL, 0, NULL, NULL);
    void *sresp = CFDictionaryCreateMutable(NULL, 0, NULL, NULL);
    hook_setup_ctx_t ssetup = { .session = session, .request = sreq, .response = sresp, .result = 0 };
    cp_iap_channel_on_setup_response(&ssetup);
    assert(ssetup.result == 0);
    void *k_streams = CFStringCreateWithCString(NULL, "streams", 0x08000100);
    void *k_port = CFStringCreateWithCString(NULL, "dataPort", 0x08000100);
    void *streams = CFDictionaryGetValue(sresp, k_streams);
    assert(streams && CFArrayGetCount(streams) == 1);
    int64_t data_port = CFDictionaryGetInt64(CFArrayGetValueAtIndex(streams, 0), k_port, NULL);
    assert(data_port == 6200 || data_port == 6100 || data_port == 5010);
    CFRelease(k_port); CFRelease(k_streams); CFRelease(sreq); CFRelease(sresp);

    /* 3. disableBluetooth BEFORE RECORD + proven round-trip MUST be deferred (not dropped, not off-queue)!
     *    Release caller refs immediately to verify hook owns its own CFRetain/CFRelease cleanly. */
    void *cmd_dbt = CFStringCreateWithCString(NULL, "disableBluetooth", 0x08000100);
    void *dbt_qual = CFStringCreateWithCString(NULL, "bt-qual-1", 0x08000100);
    void *dbt_params = CFDictionaryCreateMutable(NULL, 0, NULL, NULL);
    void *k_tag = CFStringCreateWithCString(NULL, "tag", 0x08000100);
    CFDictionarySetInt64(dbt_params, k_tag, 42);
    hook_control_ctx_t c_dbt = {
        .session = session, .flags = 1u, .command = cmd_dbt,
        .qualifier = dbt_qual, .params = dbt_params, .handled = 0, .result = 0
    };
    cp_iap_channel_on_control(&c_dbt);
    CFRelease(dbt_qual);
    CFRelease(dbt_params);
    assert(c_dbt.handled == 1 && c_dbt.result == 0);
    assert(drain_test_http_queue() == 0);
    assert(g_sess_ctrl_calls == 0);

    /* 4. RTSP RECORD -> worker connects to daemon after settle. */
    uint64_t recorded_ms = test_now_ms();
    cp_iap_channel_on_record(session);
    int dfd = accept(daemon_lfd, NULL, NULL);
    assert(dfd >= 0);

    /* 5. Daemon sends iAP2 marker -> outbound iAPSendMessage must use CFStringRef "type"! */
    const uint8_t marker[6] = { 0xff, 0x55, 0x02, 0x00, 0xee, 0x10 };
    assert(send(dfd, marker, sizeof(marker), 0) == (ssize_t)sizeof(marker));
    for (int i = 0; i < 100; ++i) {
        pthread_mutex_lock(&g_test_lock);
        int got = g_sent_events;
        pthread_mutex_unlock(&g_test_lock);
        if (got > 0) break;
        usleep(10000);
    }
    pthread_mutex_lock(&g_test_lock);
    assert(g_sent_events == 1 && g_last_sent_len == sizeof(marker) &&
           memcmp(g_last_sent, marker, sizeof(marker)) == 0);
    pthread_mutex_unlock(&g_test_lock);

    /* 6. Phone dials DataStream 130 TCP port, sends 'comm' package, then CLOSES TCP. */
    int pfd = socket(AF_INET, SOCK_STREAM, 0);
    assert(pfd >= 0);
    struct sockaddr_in pa;
    memset(&pa, 0, sizeof(pa));
    pa.sin_family = AF_INET;
    pa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    pa.sin_port = htons((uint16_t)data_port);
    assert(connect(pfd, (struct sockaddr *)&pa, sizeof(pa)) == 0);
    /* Build 1 mock-encrypted APTransportPackage ('comm' + 4B payload "PING"). */
    uint8_t frame[2 + 36 + 16];
    memset(frame, 0, sizeof(frame));
    frame[0] = 36; frame[1] = 0; /* 2B LE plaintext length */
    frame[2 + 3] = 36;           /* 4B BE package size */
    memcpy(frame + 2 + 16, "comm", 4);
    memcpy(frame + 2 + 32, "PING", 4);
    assert(send(pfd, frame, sizeof(frame), 0) == (ssize_t)sizeof(frame));
    uint8_t rx[16] = {0};
    assert(recv(dfd, rx, 4, MSG_WAITALL) == 4 && memcmp(rx, "PING", 4) == 0);
    close(pfd); /* DataStream 130 closes — worker MUST stay alive! */
    usleep(50000);

    /* 7. Phone sends iAPSendMessage via RTSP control AFTER DataStream 130 closed -> still relayed! */
    void *cmd_iap = CFStringCreateWithCString(NULL, "iAPSendMessage", 0x08000100);
    void *cparams = CFDictionaryCreateMutable(NULL, 0, NULL, NULL);
    void *k_data = CFStringCreateWithCString(NULL, "data", 0x08000100);
    void *payload = CFDataCreate(NULL, (const uint8_t *)"PONG", 4);
    CFDictionarySetValue(cparams, k_data, payload);
    hook_control_ctx_t c_iap = { .session = session, .command = cmd_iap, .params = cparams };
    cp_iap_channel_on_control(&c_iap);
    assert(c_iap.handled == 1 && c_iap.result == 0);
    assert(recv(dfd, rx, 4, MSG_WAITALL) == 4 && memcmp(rx, "PONG", 4) == 0);
    CFRelease(payload); CFRelease(k_data); CFRelease(cparams); CFRelease(cmd_iap);

    /* 7b. After bidirectional proof (tx>0 && rx>0), iap_channel_worker MUST NOT call
     *     AirPlayReceiverSessionControl off-queue! Even on a QUIET session (zero further
     *     RTSP commands), proof completion schedules ONE async job on http_queue. */
    /*     Not before the hold after RECORD is over, and then without any further traffic. */
    for (int i = 0; i < 300; ++i) {
        pthread_mutex_lock(&g_test_lock);
        int qn = g_http_job_count;
        pthread_mutex_unlock(&g_test_lock);
        if (qn > 0) break;
        usleep(10000);
    }
    assert(test_now_ms() - recorded_ms >= IAP_DISABLE_BT_HOLD_MS);
    pthread_mutex_lock(&g_test_lock);
    assert(g_sess_ctrl_calls == 0 && g_sess_ctrl_off_thread_calls == 0);
    assert(g_http_job_count == 1);
    pthread_mutex_unlock(&g_test_lock);

    assert(drain_test_http_queue() == 1);
    pthread_mutex_lock(&g_test_lock);
    assert(g_sess_ctrl_calls == 1 && g_sess_ctrl_off_thread_calls == 0);
    assert(g_sess_ctrl_last_flags == 1u);
    assert(strcmp(g_sess_ctrl_last_qual, "bt-qual-1") == 0);
    assert(g_sess_ctrl_last_param_val == 42);
    pthread_mutex_unlock(&g_test_lock);
    /* No duplicate jobs scheduled. */
    assert(drain_test_http_queue() == 0);

    /* 8. disableBluetooth NOW (proven active + daemon + tx_ok + rx_cnt) MUST be allowed! */
    hook_control_ctx_t c_dbt2 = { .session = session, .command = cmd_dbt, .handled = 0, .result = 0 };
    cp_iap_channel_on_control(&c_dbt2);
    assert(c_dbt2.handled == 0);
    assert(drain_test_http_queue() == 0);
    assert(g_sess_ctrl_calls == 1);

    /* 8b. Scoped type-130 TEARDOWN clears DataStream listener/client ONLY, preserving worker + iAPSendMessage relay! */
    void *treq = CFDictionaryCreateMutable(NULL, 0, NULL, NULL);
    void *tarr = CFArrayCreateMutable(NULL, 0, NULL);
    void *tentry = CFDictionaryCreateMutable(NULL, 0, NULL, NULL);
    void *tk_streams = CFStringCreateWithCString(NULL, "streams", 0x08000100);
    void *tk_type = CFStringCreateWithCString(NULL, "type", 0x08000100);
    CFDictionarySetInt64(tentry, tk_type, CP_IAP_STREAM_TYPE);
    CFArrayAppendValue(tarr, tentry);
    CFDictionarySetValue(treq, tk_streams, tarr);
    cp_iap_channel_teardown(session, treq);
    CFRelease(tk_type); CFRelease(tk_streams); CFRelease(tentry); CFRelease(tarr); CFRelease(treq);
    usleep(50000);
    /* iAPSendMessage MUST still relay to daemon after scoped type-130 teardown! */
    void *cmd_iap2 = CFStringCreateWithCString(NULL, "iAPSendMessage", 0x08000100);
    void *cparams2 = CFDictionaryCreateMutable(NULL, 0, NULL, NULL);
    void *k_data2 = CFStringCreateWithCString(NULL, "data", 0x08000100);
    void *payload2 = CFDataCreate(NULL, (const uint8_t *)"STIL", 4);
    CFDictionarySetValue(cparams2, k_data2, payload2);
    hook_control_ctx_t c_iap2 = { .session = session, .command = cmd_iap2, .params = cparams2 };
    cp_iap_channel_on_control(&c_iap2);
    assert(c_iap2.handled == 1 && c_iap2.result == 0);
    assert(recv(dfd, rx, 4, MSG_WAITALL) == 4 && memcmp(rx, "STIL", 4) == 0);
    CFRelease(payload2); CFRelease(k_data2); CFRelease(cparams2); CFRelease(cmd_iap2);

    /* 8c. Daemon disconnect + reconnect MUST reset disableBluetooth readiness until new bidirectional proof! */
    close(dfd);
    dfd = accept(daemon_lfd, NULL, NULL);
    assert(dfd >= 0);
    usleep(30000);
    void *dbt_params3 = CFDictionaryCreateMutable(NULL, 0, NULL, NULL);
    CFDictionarySetInt64(dbt_params3, k_tag, 99);
    hook_control_ctx_t c_dbt3 = {
        .session = session, .flags = 1u, .command = cmd_dbt,
        .qualifier = NULL, .params = dbt_params3, .handled = 0, .result = 0
    };
    cp_iap_channel_on_control(&c_dbt3);
    CFRelease(dbt_params3);
    assert(c_dbt3.handled == 1 && c_dbt3.result == 0);

    /* 8d. Once bidirectional proof returns, an async job is queued on http_queue; if a direct
     *     disableBluetooth arrives first on http_queue, it clears pending state so draining the
     *     already-queued async job does NOT duplicate AirPlayReceiverSessionControl! */
    assert(send(dfd, marker, sizeof(marker), 0) == (ssize_t)sizeof(marker));
    for (int i = 0; i < 100; ++i) {
        pthread_mutex_lock(&g_test_lock);
        int got = g_sent_events;
        pthread_mutex_unlock(&g_test_lock);
        if (got >= 2) break;
        usleep(10000);
    }
    void *cmd_iap3 = CFStringCreateWithCString(NULL, "iAPSendMessage", 0x08000100);
    void *cparams3 = CFDictionaryCreateMutable(NULL, 0, NULL, NULL);
    void *k_data3 = CFStringCreateWithCString(NULL, "data", 0x08000100);
    void *payload3 = CFDataCreate(NULL, (const uint8_t *)"RPRV", 4);
    CFDictionarySetValue(cparams3, k_data3, payload3);
    hook_control_ctx_t c_iap3 = { .session = session, .command = cmd_iap3, .params = cparams3 };
    cp_iap_channel_on_control(&c_iap3);
    assert(c_iap3.handled == 1 && c_iap3.result == 0);
    assert(recv(dfd, rx, 4, MSG_WAITALL) == 4 && memcmp(rx, "RPRV", 4) == 0);
    CFRelease(payload3); CFRelease(k_data3); CFRelease(cparams3); CFRelease(cmd_iap3);
    for (int i = 0; i < 50; ++i) {
        pthread_mutex_lock(&g_test_lock);
        int qn = g_http_job_count;
        pthread_mutex_unlock(&g_test_lock);
        if (qn > 0) break;
        usleep(10000);
    }
    pthread_mutex_lock(&g_test_lock);
    assert(g_http_job_count == 1 && g_sess_ctrl_calls == 1);
    pthread_mutex_unlock(&g_test_lock);

    hook_control_ctx_t c_dbt4 = { .session = session, .flags = 1u, .command = cmd_dbt, .handled = 0, .result = 0 };
    cp_iap_channel_on_control(&c_dbt4);
    assert(c_dbt4.handled == 0);
    /* Draining the already-queued async job MUST be a safe no-op! */
    assert(drain_test_http_queue() == 1);
    pthread_mutex_lock(&g_test_lock);
    assert(g_sess_ctrl_calls == 1 && g_sess_ctrl_off_thread_calls == 0);
    pthread_mutex_unlock(&g_test_lock);

    /* 8e. Teardown while an async replay job is STILL queued on http_queue:
     *     teardown cancels pending state, and draining the stale job afterward MUST NOT call sess_ctrl! */
    close(dfd);
    dfd = accept(daemon_lfd, NULL, NULL);
    assert(dfd >= 0);
    usleep(30000);
    void *dbt_params5 = CFDictionaryCreateMutable(NULL, 0, NULL, NULL);
    CFDictionarySetInt64(dbt_params5, k_tag, 123);
    hook_control_ctx_t c_dbt5 = {
        .session = session, .flags = 1u, .command = cmd_dbt,
        .qualifier = NULL, .params = dbt_params5, .handled = 0, .result = 0
    };
    cp_iap_channel_on_control(&c_dbt5);
    CFRelease(dbt_params5);
    assert(c_dbt5.handled == 1 && c_dbt5.result == 0);
    assert(send(dfd, marker, sizeof(marker), 0) == (ssize_t)sizeof(marker));
    for (int i = 0; i < 100; ++i) {
        pthread_mutex_lock(&g_test_lock);
        int got = g_sent_events;
        pthread_mutex_unlock(&g_test_lock);
        if (got >= 3) break;
        usleep(10000);
    }
    void *cmd_iap4 = CFStringCreateWithCString(NULL, "iAPSendMessage", 0x08000100);
    void *cparams4 = CFDictionaryCreateMutable(NULL, 0, NULL, NULL);
    void *k_data4 = CFStringCreateWithCString(NULL, "data", 0x08000100);
    void *payload4 = CFDataCreate(NULL, (const uint8_t *)"TRDN", 4);
    CFDictionarySetValue(cparams4, k_data4, payload4);
    hook_control_ctx_t c_iap4 = { .session = session, .command = cmd_iap4, .params = cparams4 };
    cp_iap_channel_on_control(&c_iap4);
    assert(recv(dfd, rx, 4, MSG_WAITALL) == 4 && memcmp(rx, "TRDN", 4) == 0);
    CFRelease(payload4); CFRelease(k_data4); CFRelease(cparams4); CFRelease(cmd_iap4);
    for (int i = 0; i < 50; ++i) {
        pthread_mutex_lock(&g_test_lock);
        int qn = g_http_job_count;
        pthread_mutex_unlock(&g_test_lock);
        if (qn > 0) break;
        usleep(10000);
    }
    pthread_mutex_lock(&g_test_lock);
    assert(g_http_job_count == 1);
    pthread_mutex_unlock(&g_test_lock);

    CFRelease(k_tag);
    CFRelease(cmd_dbt);

    /* 9. Clean teardown joins worker without leaks or double-close, and cancels the queued job. */
    cp_iap_channel_teardown(session, NULL);
    assert(drain_test_http_queue() == 1);
    pthread_mutex_lock(&g_test_lock);
    assert(g_sess_ctrl_calls == 1 && g_sess_ctrl_off_thread_calls == 0);
    pthread_mutex_unlock(&g_test_lock);
    close(dfd);
    close(daemon_lfd);
    CFRelease(session);
    puts("iap_channel runtime: CFString key, PF fixed port, RECORD relay, async http_queue disableBluetooth replay, teardown fence, scoped 130 teardown, reconnect gate reset PASS");
    return 0;
}
