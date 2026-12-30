/* Actual media admission/teardown code; CF and key derivation are fixtures.
 * Host libc exports are renamed. ARM32 pointer ABI/crypto remain QEMU checks. */
#include <unistd.h>
#define ENABLE_LOGGING 0
#define close test_media_close
#define sendto test_media_sendto
#include "../hook/wireless/media.c"
#undef close
#undef sendto
#include <assert.h>
#include <time.h>

struct object { uint32_t kind; int type; uint64_t id, format; int64_t control_port; };
static struct object request={1}, array={2}, descriptions[4];
static int stream_count;
static int streams_present=1, encrypted=1, derive_error, derive_calls, derive_fail_call;
static int compressed_enabled;
static int buffered_available,buffered_result,buffered_calls;
int spa_buffered_wireless_validate(void *session,const void *descriptor)
{ assert(session&&descriptor);++buffered_calls;return buffered_available?buffered_result:kUnsupportedErr; }
int cp_wireless_audio_enabled(void) { return compressed_enabled; }
uint64_t cp_audio_codec_formats(void) { return CP_AUDIO_AAC|CP_AUDIO_OPUS; }
int cp_wireless_audio_receive(void *j,uint32_t t,const void *p,size_t n)
{ (void)j;(void)t;(void)p;(void)n;assert(!"not an audio packet fixture");return -1; }
int cp_wireless_audio_encode(void *j,uint32_t t,const uint8_t *p,size_t n,cp_audio_emit emit,void *c)
{ (void)j;(void)t;(void)p;(void)n;(void)emit;(void)c;assert(!"not an audio packet fixture");return -1; }
/* Contract suites do not feed ciphertext; never stand in for real crypto. */
int cp_pair_open(const uint8_t *k,const uint8_t *n,const void *a,size_t al,const void *c,size_t l,const uint8_t *t,void *p)
{(void)k;(void)n;(void)a;(void)al;(void)c;(void)l;(void)t;(void)p;assert(!"unexpected crypto call in admission fixture");return kAuthenticationErr;}
/* Model an audio worker stalled while owning media_lock. A 110 header/body
 * must still get through the production reader; no crypto claim is made here.
 * The fixture transport also verifies registry locks are released before I/O. */
struct screen_contention {
    pthread_mutex_t lock;
    pthread_cond_t done;
    int complete, calls;
    uint8_t header[128], body[32];
};
static int read_unencrypted_screen(void *net,size_t min,size_t max,void *out,
                                    size_t *got,int flags,int timeout)
{
    struct screen_contention *s=net;
    assert(min==max && flags==7 && timeout==9);
    assert(!pthread_mutex_trylock(&screen_readers_lock));
    pthread_mutex_unlock(&screen_readers_lock);
    assert(s->calls<2 && max==(s->calls?sizeof(s->body):sizeof(s->header)));
    memcpy(out,s->calls?s->body:s->header,max);*got=max;++s->calls;
    return 0;
}
static void *read_screen_during_audio(void *net)
{
    struct screen_contention *s=net;
    uint8_t header[128],body[32];size_t got=0;
    assert(!screen_read(net,sizeof(header),sizeof(header),header,&got,7,9));
    assert(got==sizeof(header) && !memcmp(header,s->header,got));
    assert(!screen_read(net,sizeof(body),sizeof(body),body,&got,7,9));
    assert(got==sizeof(body) && !memcmp(body,s->body,got));
    pthread_mutex_lock(&s->lock);s->complete=1;
    pthread_cond_signal(&s->done);pthread_mutex_unlock(&s->lock);
    return NULL;
}
static void check_screen_audio_contention(void)
{
    struct screen_contention s={.lock=PTHREAD_MUTEX_INITIALIZER,.done=PTHREAD_COND_INITIALIZER};
    struct screen_reader r={.net=&s,.real=read_unencrypted_screen};
    pthread_t worker;
    struct timespec deadline;
    int complete;
    cp210_set(s.header,0,sizeof(s.body));s.header[4]=1;
    memset(s.body,0x5a,sizeof(s.body));
    pthread_mutex_lock(&screen_readers_lock);assert(!readers[0]);readers[0]=&r;
    pthread_mutex_unlock(&screen_readers_lock);
    pthread_mutex_lock(&media_lock);
    assert(!pthread_create(&worker,NULL,read_screen_during_audio,&s));
    assert(!clock_gettime(CLOCK_REALTIME,&deadline));deadline.tv_sec+=2;
    pthread_mutex_lock(&s.lock);
    while(!s.complete) {
        int err=pthread_cond_timedwait(&s.done,&s.lock,&deadline);
        if(err==ETIMEDOUT)break;
        assert(!err);
    }
    complete=s.complete;
    pthread_mutex_unlock(&s.lock);
    /* Release and join even on negative control: no stuck test worker. */
    pthread_mutex_unlock(&media_lock);assert(!pthread_join(worker,NULL));
    pthread_mutex_lock(&screen_readers_lock);readers[0]=NULL;
    pthread_mutex_unlock(&screen_readers_lock);
    assert(complete && "wireless 110 waited behind the audio/media lock");
    assert(s.calls==2 && !r.body && !r.nonce);
    uint8_t header[128];size_t got=123;
    assert(screen_read(&s,sizeof(header),sizeof(header),header,&got,7,9)==kStateErr && !got);
    pthread_cond_destroy(&s.done);pthread_mutex_destroy(&s.lock);
    puts("wireless110: header/body independent of held audio/media lock, registry unlocked before I/O PASS");
}
static void once_done(void) {}
static void *str(void *a,const char *s,unsigned enc) { (void)a;(void)enc;return (void *)s; }
static void release(const void *p) { (void)p; }
static uint32_t type(const void *p) { return ((const struct object *)p)->kind; }
static uint32_t dict_type(void) { return 1; }
static uint32_t array_type(void) { return 2; }
static uint32_t str_type(void) { return 3; }
struct cf_str_obj { uint32_t kind; const char *text; };
static struct cf_str_obj audio_type_obj;
static void *audio_type_value;
static unsigned copy_text_calls;
static uint8_t copy_text(const void *v,char *out,int size,unsigned enc) {
    const struct cf_str_obj *s=v;
    (void)enc;++copy_text_calls;
    assert(s->kind==3);
    return snprintf(out,(size_t)size,"%s",s->text)<size;
}
static void *get_value(const void *d,const void *k) {
    if(d==&descriptions[0] && !strcmp(k,"audioType"))return audio_type_value;
    return d==&request && streams_present && !strcmp(k,"streams") ? &array : NULL;
}
static int count(const void *a) { (void)a;return stream_count; }
static void *at(const void *a,int i) { (void)a;return &descriptions[i]; }
static int64_t integer(void *d,const void *k,int *e) {
    struct object *o=d;
    if(e)*e=0;
    if(!strcmp(k,"type"))return o->type;
    if(!strcmp(k,"streamConnectionID"))return o->id;
    if(!strcmp(k,"audioFormat"))return o->format;
    if(!strcmp(k,"controlPort") && o->control_port>0)return o->control_port;
    if(e)*e=-6705;
    return 0;
}
static int set_integer(void *d,const void *k,int64_t n) {
    struct object *o=d;
    if(!strcmp(k,"type"))o->type=(int)n;
    else if(!strcmp(k,"streamConnectionID"))o->id=(uint64_t)n;
    else if(!strcmp(k,"controlPort"))o->control_port=n;
    else assert(!"unexpected mutation");
    return 0;
}
static int pair_free_calls;
int cp_pair_is_encrypted(const cp_pair_connection *p) { (void)p;return encrypted; }
void cp_pair_connection_free(cp_pair_connection *p) { (void)p; ++pair_free_calls; }
int cp_pair_derive(cp_pair_connection *p,const char *s,const char *i,uint8_t k[32]) {
    (void)p;assert(s && i);memset(k,0,32);
    return ++derive_calls==derive_fail_call?-6754:derive_error;
}
static void reset(void) {
    memset(sessions,0,sizeof(sessions));
    descriptions[0]=(struct object){1,110,1,UINT64_C(1)<<2};
    stream_count=1;streams_present=1;array.kind=2;encrypted=1;derive_error=0;
    derive_calls=derive_fail_call=0;
    buffered_available=buffered_result=buffered_calls=0;
}
void *test_media_request(void) { return &request; }
void test_media_reset(void) { reset(); }
void test_media_encrypted(int value) { encrypted=value; }
void test_media_register_event_fd(int fd)
{
    pthread_mutex_lock(&event_lock);
    memset(&events[0], 0, sizeof(events[0]));
    events[0].used = 1;
    events[0].fd = fd;
    events[0].transport = (cp_pair_connection *)(uintptr_t)0x5;
    __atomic_store_n(&event_fds[0], fd, __ATOMIC_RELEASE);
    __atomic_store_n(&event_active_count, 1u, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&event_lock);
}
void test_media_arm_stalled_event(int fd, void *session, uint64_t age_ms, uint64_t write_ms)
{
    uint64_t now = media_now_ms();
    assert(now > age_ms && age_ms >= write_ms);
    pthread_mutex_lock(&event_lock);
    memset(&events[0], 0, sizeof(events[0]));
    events[0].used = 1;
    events[0].fd = fd;
    events[0].session = session;
    events[0].session_gen = 99u;
    events[0].transport = (cp_pair_connection *)(uintptr_t)0x5;
    events[0].in_flight = 1;
    events[0].write_done = 1;
    events[0].seq = 5u;
    events[0].req_start_ms = now - age_ms;
    events[0].write_done_ms = now - age_ms + write_ms;
    snprintf(events[0].kind, sizeof(events[0].kind), "cmd:iAPSendMessage");
    __atomic_store_n(&event_fds[0], fd, __ATOMIC_RELEASE);
    __atomic_store_n(&event_active_count, 1u, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&event_lock);
}
void test_media_screen_socket(void *session, int fd)
{
    static struct screen_reader reader;
    pthread_mutex_lock(&screen_readers_lock);
    assert(!session || !readers[0]);
    reader.session = session;
    reader.sock_fd = fd;
    readers[0] = session ? &reader : NULL;
    pthread_mutex_unlock(&screen_readers_lock);
}
void test_media_clear_event_fd(void)
{
    pthread_mutex_lock(&event_lock);
    memset(&events[0], 0, sizeof(events[0]));
    __atomic_store_n(&event_fds[0], -1, __ATOMIC_RELEASE);
    __atomic_store_n(&event_active_count, 0u, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&event_lock);
}
void test_media_event_lock(int acquire)
{
    if (acquire) pthread_mutex_lock(&event_lock);
    else pthread_mutex_unlock(&event_lock);
}
void test_media_write_result(int rc);
static void check_events_write_deadline(void)
{
    int pair[2], result = -1;
    struct cp_events_stall_info stall;
    void *session = (void *)(uintptr_t)0xA001u;
    char req[] = "POST /command HTTP/1.1\r\nContent-Length: 0\r\n\r\n";
    struct iovec iov = { .iov_base = req, .iov_len = sizeof(req) - 1u };
    struct iovec *vecs = &iov;
    int count = 1;
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    test_media_register_event_fd(pair[0]);
    struct event_slot *ev = &events[0];
    ev->session = session;
    test_media_write_result(EWOULDBLOCK);
    assert(cp_media_event_write(pair[0], &vecs, &count, &result) && result == EWOULDBLOCK);
    assert(ev->in_flight && !ev->write_done && ev->tx_eagain == 1u);
    /* Simulate 9.9s of backpressure before the retry succeeds. */
    uint64_t started = ev->req_start_ms - (CP_EVENTS_RECOVERY_MS - 100u);
    ev->req_start_ms = started;
    test_media_write_result(0);
    assert(cp_media_event_write(pair[0], &vecs, &count, &result) && result == 0);
    assert(ev->write_done && ev->req_start_ms == started && ev->write_done_ms > started);
    uint64_t sent = ev->write_done_ms;
    assert(!cp_media_events_take_recovery(session, sent - 1u, &stall));
    assert(!cp_media_events_take_recovery(session, started + CP_EVENTS_RECOVERY_MS, &stall));
    assert(!cp_media_events_take_recovery(session, sent + CP_EVENTS_RECOVERY_MS - 1u, &stall));
    assert(!ev->shut_down && !ev->recovery_fired);
    assert(cp_media_events_take_recovery(session, sent + CP_EVENTS_RECOVERY_MS, &stall));
    assert(stall.write_done && stall.tx_eagain == 1u);
    assert(stall.write_ms == sent - started);
    assert(stall.age_ms == sent - started + CP_EVENTS_RECOVERY_MS);
    char byte;
    assert(recv(pair[1], &byte, 1, MSG_DONTWAIT) == 0);
    test_media_clear_event_fd();
    assert(!close(pair[0]) && !close(pair[1]));
    /* A request that never flushes still expires from its first attempt. */
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    test_media_register_event_fd(pair[0]);
    ev->session = session;
    test_media_write_result(EWOULDBLOCK);
    assert(cp_media_event_write(pair[0], &vecs, &count, &result) && result == EWOULDBLOCK);
    assert(!cp_media_events_take_recovery(session, ev->req_start_ms + CP_EVENTS_RECOVERY_MS - 1u, &stall));
    assert(cp_media_events_take_recovery(session, ev->req_start_ms + CP_EVENTS_RECOVERY_MS, &stall));
    assert(!stall.write_done && stall.age_ms == CP_EVENTS_RECOVERY_MS);
    test_media_write_result(0);
    test_media_clear_event_fd();
    assert(!close(pair[0]) && !close(pair[1]));
    puts("wireless events: a delayed write leaves a full reply window PASS");
}
static void check_events_diagnostics(void)
{
    /* Real binary plists generated by Python plistlib (FMT_BINARY). */
    static const uint8_t bplist_hid[] = {
        98,112,108,105,115,116,48,48,209,1,2,84,116,121,112,101,
        93,104,105,100,83,101,110,100,82,101,112,111,114,116,8,11,
        16,0,0,0,0,0,0,1,1,0,0,0,0,0,0,0,3,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,30
    };
    static const uint8_t bplist_modes[] = {
        98,112,108,105,115,116,48,48,210,1,2,3,6,86,112,97,114,97,109,115,
        84,116,121,112,101,209,4,5,86,115,99,114,101,101,110,16,1,91,99,104,
        97,110,103,101,77,111,100,101,115,8,13,20,25,28,35,37,0,0,0,0,0,0,1,
        1,0,0,0,0,0,0,0,7,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,49
    };
    char kind[40];
    /* 1. Multi-iovec POST /command + bplist00 body -> cmd:hidSendReport. */
    char hdr[] = "POST /command HTTP/1.1\r\nContent-Type: application/x-apple-binary-plist\r\n\r\n";
    struct iovec vecs[2] = {
        { .iov_base = hdr, .iov_len = sizeof(hdr) - 1u },
        { .iov_base = (void *)bplist_hid, .iov_len = sizeof(bplist_hid) }
    };
    cp_media_extract_event_kind(vecs, 2, kind, sizeof(kind));
    assert(strcmp(kind, "cmd:hidSendReport") == 0);

    /* 2. Inline body after CRLFCRLF -> cmd:changeModes. */
    uint8_t combined[256];
    size_t hlen = sizeof(hdr) - 1u;
    memcpy(combined, hdr, hlen);
    memcpy(combined + hlen, bplist_modes, sizeof(bplist_modes));
    struct iovec single = { .iov_base = combined, .iov_len = hlen + sizeof(bplist_modes) };
    cp_media_extract_event_kind(&single, 1, kind, sizeof(kind));
    assert(strcmp(kind, "cmd:changeModes") == 0);

    /* 3. Non-bplist request falls back to sanitized HTTP request line. */
    char fb[] = "POST /feedback HTTP/1.1\r\nCSeq: 7\r\n\r\n";
    struct iovec fb_iov = { .iov_base = fb, .iov_len = sizeof(fb) - 1u };
    cp_media_extract_event_kind(&fb_iov, 1, kind, sizeof(kind));
    assert(strcmp(kind, "POST /feedback") == 0);

    /* 4. Malformed / truncated / overflow bplist inputs never crash or match. */
    uint8_t bad[sizeof(bplist_hid)];
    memcpy(bad, bplist_hid, sizeof(bad));
    bad[sizeof(bad) - 1] = 0xFF; /* off_table beyond end */
    assert(cp_media_extract_bplist_type(bad, sizeof(bad), kind, sizeof(kind)) == 0);
    memcpy(bad, bplist_hid, sizeof(bad));
    bad[sizeof(bad) - 25] = 0; /* ref_size = 0 */
    assert(cp_media_extract_bplist_type(bad, sizeof(bad), kind, sizeof(kind)) == 0);
    assert(cp_media_extract_bplist_type(bplist_hid, 39u, kind, sizeof(kind)) == 0);
    assert(cp_media_extract_bplist_type(NULL, 100u, kind, sizeof(kind)) == 0);

    /* 5. HTTP response status parser. */
    uint8_t msg[9000];
    memset(msg, 0, sizeof(msg));
    const char resp200[] = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n";
    memcpy(msg + CP210_MSG_HEADER, resp200, sizeof(resp200) - 1u);
    cp210_set(msg, CP210_MSG_HEADER_LENGTH, (uint32_t)(sizeof(resp200) - 1u));
    assert(cp_media_parse_http_status(msg) == 200);
    const char resp503[] = "HTTP/1.1 503 Busy\r\n\r\n";
    memcpy(msg + CP210_MSG_HEADER, resp503, sizeof(resp503) - 1u);
    cp210_set(msg, CP210_MSG_HEADER_LENGTH, (uint32_t)(sizeof(resp503) - 1u));
    assert(cp_media_parse_http_status(msg) == 503);
    cp210_set(msg, CP210_MSG_HEADER_LENGTH, 4u);
    assert(cp_media_parse_http_status(msg) == 0);

    /* 6. Events stall detector: triggers after 2000ms, throttles repeats, and
     *    never blocks when event_lock is held (trylock fast path). */
    test_media_register_event_fd(77);
    uint64_t now = media_now_ms();
    assert(now > 10000u);
    pthread_mutex_lock(&event_lock);
    events[0].in_flight = 1;
    events[0].write_done = 1;
    events[0].seq = 9;
    events[0].req_start_ms = now - 3500u;
    /* Simulate a final write completing after the poll sampled its clock
     * but before trylock. Keep it ahead of the clock without sleeping. */
    events[0].write_done_ms = UINT64_MAX;
    snprintf(events[0].kind, sizeof(events[0].kind), "cmd:hidSendReport");
    /* Calling while event_lock is held must return immediately via trylock! */
    __atomic_store_n(&event_io_op, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&event_io_enter_ms, now - 3000u, __ATOMIC_RELEASE);
    cp_media_events_check_stall();
    __atomic_store_n(&event_io_enter_ms, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&event_io_op, 0, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&event_lock);
    cp_media_events_check_stall();
    assert(!events[0].stall_log_count && !events[0].last_stall_log_ms);
    /* The next coherent snapshot still logs once, then throttles repeats. */
    events[0].write_done_ms = now - 3495u;
    cp_media_events_check_stall();
    assert(events[0].stall_log_count == 1u);
    cp_media_events_check_stall();
    assert(events[0].stall_log_count == 1u);

    /* 7. Events stall recovery: session-scoped, 10s deadline, latched once,
     *    immune to idle sockets / clock failure / clock regression / retirement. */
    struct cp_events_stall_info stall;
    void *sess_a = (void *)(uintptr_t)0xA001u;
    void *sess_b = (void *)(uintptr_t)0xB002u;
    pthread_mutex_lock(&event_lock);
    events[0].session = sess_a;
    events[0].session_gen = 42u;
    events[0].retired = 0;
    events[0].recovery_fired = 0;
    events[0].shut_down = 0;
    events[0].in_flight = 0;
    events[0].req_start_ms = now;
    events[0].write_done_ms = now;
    events[0].tx_eagain = 2u;
    events[0].rx_eagain = 11u;
    events[0].completed = 1700u;
    pthread_mutex_unlock(&event_lock);
    /* Idle socket never triggers even far past deadline. */
    assert(cp_media_events_take_recovery(sess_a, now + CP_EVENTS_RECOVERY_MS + 60000u, &stall) == 0);
    /* Arm an in-flight request. */
    pthread_mutex_lock(&event_lock);
    events[0].in_flight = 1;
    events[0].write_done = 1;
    pthread_mutex_unlock(&event_lock);
    /* Wrong session, clock failure (0), clock regression, and 1ms before deadline must not fire. */
    assert(cp_media_events_take_recovery(sess_b, now + CP_EVENTS_RECOVERY_MS + 1000u, &stall) == 0);
    assert(cp_media_events_take_recovery(sess_a, 0, &stall) == 0);
    assert(cp_media_events_take_recovery(sess_a, now - 1u, &stall) == 0);
    assert(cp_media_events_take_recovery(sess_a, now + CP_EVENTS_RECOVERY_MS - 1u, &stall) == 0);
    /* Exact deadline triggers once and reports full snapshot. */
    assert(cp_media_events_take_recovery(sess_a, now + CP_EVENTS_RECOVERY_MS, &stall) == 1);
    assert(stall.fd == 77 && stall.seq == 9u && stall.write_done == 1);
    assert(stall.tx_eagain == 2u && stall.rx_eagain == 11u && stall.completed == 1700u);
    assert(stall.age_ms == CP_EVENTS_RECOVERY_MS);
    assert(strcmp(stall.kind, "cmd:hidSendReport") == 0);
    /* Latched: subsequent polls must not re-fire. */
    assert(cp_media_events_take_recovery(sess_a, now + CP_EVENTS_RECOVERY_MS + 5000u, &stall) == 0);
    /* Shutdown events socket is also latched once per slot (use real socketpair). */
    int sp[2] = { -1, -1 };
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0);
    pthread_mutex_lock(&event_lock);
    events[0].fd = sp[0];
    events[0].recovery_fired = 0;
    events[0].shut_down = 0;
    __atomic_store_n(&event_fds[0], sp[0], __ATOMIC_RELEASE);
    pthread_mutex_unlock(&event_lock);
    /* M1: If unread reply bytes are already queued in kernel RX buffer (FIONREAD > 0),
     * recovery must NOT fire (local main_queue reader delay, not a dead peer). */
    assert(write(sp[1], "HTTP/1.1 200 OK\r\n\r\n", 19) == 19);
    assert(cp_media_events_take_recovery(sess_a, now + CP_EVENTS_RECOVERY_MS + 5000u, &stall) == 0);
    char drain_buf[32];
    assert(read(sp[0], drain_buf, sizeof(drain_buf)) == 19);
    /* Once RX buffer is empty (FIONREAD == 0), recovery fires cleanly and shuts down
     * the stalled socket atomically inside take_recovery (peer immediately sees EOF). */
    assert(cp_media_events_take_recovery(sess_a, now + CP_EVENTS_RECOVERY_MS + 5000u, &stall) == 1);
    char probe_byte = 0;
    assert(recv(sp[1], &probe_byte, 1, 0) == 0);
    /* Independent cp_media_shutdown_events test on a second socketpair (M2 trylock + EBUSY=-1). */
    int sp2[2] = { -1, -1 };
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sp2) == 0);
    pthread_mutex_lock(&event_lock);
    events[0].fd = sp2[0];
    events[0].shut_down = 0;
    __atomic_store_n(&event_fds[0], sp2[0], __ATOMIC_RELEASE);
    /* M2: cp_media_shutdown_events must NOT block when event_lock is held (returns -1). */
    assert(cp_media_shutdown_events(sess_a) == -1);
    pthread_mutex_unlock(&event_lock);
    assert(cp_media_shutdown_events(sess_b) == 0);
    assert(cp_media_shutdown_events(sess_a) == 1);
    assert(cp_media_shutdown_events(sess_a) == 0);
    /* Peer must see EOF immediately after shutdown(SHUT_RDWR). */
    assert(recv(sp2[1], &probe_byte, 1, 0) == 0);
    assert(close(sp2[0]) == 0 && close(sp2[1]) == 0);
    /* Restore sp[0] for retirement + eviction checks. */
    pthread_mutex_lock(&event_lock);
    events[0].fd = sp[0];
    __atomic_store_n(&event_fds[0], sp[0], __ATOMIC_RELEASE);
    pthread_mutex_unlock(&event_lock);
    /* Retire generation prevents ABA match even if session pointer is reused. */
    pthread_mutex_lock(&event_lock);
    events[0].recovery_fired = 0;
    events[0].shut_down = 0;
    pthread_mutex_unlock(&event_lock);
    retire_events_for_gen(42u);
    assert(cp_media_events_take_recovery(sess_a, now + CP_EVENTS_RECOVERY_MS + 1000u, &stall) == 0);
    assert(cp_media_shutdown_events(sess_a) == 0);
    /* Retired slot also suppresses stall warning logs. */
    uint32_t logs_before = events[0].stall_log_count;
    pthread_mutex_lock(&event_lock);
    events[0].last_stall_log_ms = 0;
    pthread_mutex_unlock(&event_lock);
    cp_media_events_check_stall();
    assert(events[0].stall_log_count == logs_before);
    /* L2: Evicting a reused fd clears the stale slot cleanly and frees its transport. */
    int frees_before = pair_free_calls;
    cp_media_evict_event_fd(sp[0]);
    assert(!events[0].used && !maybe_event_fd(sp[0]) && pair_free_calls == frees_before + 1);
    test_media_clear_event_fd();
    assert(close(sp[0]) == 0 && close(sp[1]) == 0);
    puts("wireless events diagnostics + recovery: bplist type, malformed guard, HTTP status, non-blocking stall check, 10s recovery + FIONREAD/trylock/evict/retirement PASS");
}

int run_media_contract_tests(void) {
    check_events_diagnostics();
    check_events_write_deadline();
    check_screen_audio_contention();
    pthread_once(&cf_once,once_done);
    cf.string=str;cf.release=release;cf.type=type;cf.dict_type=dict_type;
    cf.array_type=array_type;cf.get=get_value;cf.count=count;cf.at=at;cf.integer=integer;cf.set_integer=set_integer;cf.ready=1;
    for(int t=100;t<=111;++t) {
        reset();descriptions[0].type=t;
        int expected=(t==100 || t==101 || t==110)?0:kUnsupportedErr;
        assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==expected);
        assert((sessions[0].owner!=NULL)==(expected==0));
    }
    /* Only a main stream with CFString audioType=speechRecognition counts as Siri. */
    cf.str_type=str_type;cf.str_cstr=copy_text;
    static const struct { int type; const char *text; int speech; } kinds[]={
        {100,"speechRecognition",1},{100,"telephony",0},{100,NULL,0},{101,"speechRecognition",0}};
    for(unsigned k=0;k<sizeof(kinds)/sizeof(kinds[0]);++k) {
        struct cp_media_audio_info info;
        reset();descriptions[0].type=kinds[k].type;
        if(kinds[k].text) { audio_type_obj=(struct cf_str_obj){3,kinds[k].text}; audio_type_value=&audio_type_obj; }
        else audio_type_value=NULL;
        assert(!cp_media_prepare((void *)1,(void *)2,&request,(void *)3));
        assert(cp_media_audio_lookup((uint8_t *)2+(kinds[k].type==101?S_ALT:S_MAIN)+32,&info));
        assert(info.is_speech==kinds[k].speech);
    }
    /* Non-CFString audioType must never reach CFStringGetCString. */
    {
        struct cp_media_audio_info info;
        struct object non_str={1,0,0,0};
        unsigned calls_before=copy_text_calls;
        reset();descriptions[0].type=100;audio_type_value=&non_str;
        assert(!cp_media_prepare((void *)1,(void *)2,&request,(void *)3));
        assert(cp_media_audio_lookup((uint8_t *)2+S_MAIN+32,&info));
        assert(!info.is_speech && copy_text_calls==calls_before);
    }
    audio_type_value=NULL;
    reset();encrypted=0;
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==kStateErr);
    reset();derive_error=-6754;
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==derive_error);
    assert(!sessions[0].owner);
    reset();derive_fail_call=3; // Events succeed; stream-key derivation fails.
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==kAuthenticationErr);
    assert(!sessions[0].owner);
    reset();array.kind=1;
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==kParamErr);
    reset();descriptions[0].id=0;
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==kParamErr);
    reset();stream_count=STREAMS+2;
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==kUnsupportedErr);
    /* Buffered APAP is owned by the wired audio module: no realtime ID or
     * KDF key, authenticated control remains mandatory, errors roll back. */
    reset();buffered_available=1;descriptions[0]=(struct object){1,103,0,0};
    assert(!cp_media_prepare((void *)1,(void *)2,&request,(void *)3));
    assert(buffered_calls==1 && sessions[0].used_count==0 && derive_calls==2);
    assert(descriptions[0].type==103 && !descriptions[0].id);
    reset();buffered_available=1;encrypted=0;descriptions[0]=(struct object){1,103,0,0};
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==kStateErr && !buffered_calls);
    reset();buffered_available=1;buffered_result=kParamErr;
    stream_count=2;descriptions[1]=(struct object){1,103,0,0};
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==kParamErr);
    assert(!sessions[0].owner);
    reset();buffered_available=1;stream_count=2;
    descriptions[0]=descriptions[1]=(struct object){1,103,0,0};
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==kUnsupportedErr);
    assert(!sessions[0].owner);
    for(int invalid=0;invalid<3;++invalid) {
        reset();descriptions[0].type=100;
        descriptions[0].format=invalid==0?0:invalid==1?3:UINT64_C(1)<<20;
        assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==kUnsupportedErr);
    }
    compressed_enabled=1;
    for(unsigned bit=22;bit<=30;++bit) {
        reset();descriptions[0].type=100;descriptions[0].format=UINT64_C(1)<<bit;
        int supported=bit==22 || bit==23 || bit>=28;
        assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==(supported?0:kUnsupportedErr));
    }
    uint8_t native_session[6000]={0};void *main_session=native_session;
    compressed_enabled=0;
    reset();descriptions[0]=(struct object){1,102,77,UINT64_C(1)<<22};
    assert(cp_media_prepare((void *)1,main_session,&request,(void *)3)==kUnsupportedErr);
    assert(descriptions[0].type==102 && !sessions[0].owner);
    compressed_enabled=1;
    reset();descriptions[0]=(struct object){1,102,77,UINT64_C(1)<<22};derive_fail_call=3;
    assert(cp_media_prepare((void *)1,main_session,&request,(void *)3)==kAuthenticationErr);
    assert(descriptions[0].type==102 && !sessions[0].owner);
    reset();descriptions[0]=(struct object){1,102,77,UINT64_C(1)<<22,6010};
    assert(!cp_media_prepare((void *)1,main_session,&request,(void *)3));
    assert(descriptions[0].type==100 && sessions[0].streams[0].type==100);
    assert(sessions[0].streams[0].wire_type==102 && sessions[0].streams[0].id==77);
    assert(sessions[0].streams[0].remote_control_port==6010);
    {
        struct cp_mh_stats mh_st;
        cp_mainhigh_control_snapshot(sessions[0].streams[0].mh_ctrl,NULL,&mh_st);
        assert(mh_st.remote_port==6010);
    }
    hook_setup_ctx_t setup={0};setup.session=main_session;setup.response=&request;
    cp_media_setup_response(&setup);
    assert(descriptions[0].type==102 && descriptions[0].id==77 && descriptions[0].control_port>0 && descriptions[0].control_port<=65535);
    cp_media_teardown_request((void *)99,&request,0);
    assert(descriptions[0].type==102); /* Other sessions never borrow this alias. */
    cp_media_teardown_request(main_session,&request,0);
    assert(descriptions[0].type==100);
    cp_media_teardown(main_session,&request,0);
    assert(!sessions[0].streams[0].active);
    descriptions[0].type=102;
    assert(cp_media_prepare((void *)1,main_session,&request,(void *)3)==kStateErr); /* no nonce reuse */
    for(unsigned bit=28;bit<=30;++bit){
        reset();descriptions[0]=(struct object){1,102,77,UINT64_C(1)<<bit};
        assert(cp_media_prepare((void *)1,main_session,&request,(void *)3)==kUnsupportedErr);
        assert(descriptions[0].type==102 && !sessions[0].owner);
    }
    compressed_enabled=0;
    // A late rejected descriptor must roll back the whole request.
    reset();stream_count=2;descriptions[1]=(struct object){1,111,2,0};
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==kUnsupportedErr);
    assert(!sessions[0].owner);
    reset();stream_count=2;descriptions[0].type=100;
    descriptions[1]=(struct object){1,101,1,UINT64_C(1)<<2};
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==kStateErr);
    assert(!sessions[0].owner); // Duplicate IDs across distinct stream types.
    reset();stream_count=3;
    descriptions[0]=(struct object){1,100,1,UINT64_C(1)<<2};
    descriptions[1]=(struct object){1,101,2,UINT64_C(1)<<2};
    descriptions[2]=(struct object){1,110,3,0};
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==0);
    assert(sessions[0].used_count==3);
    stream_count=1;
    cp_media_teardown((void *)2,&request,0);
    assert(!sessions[0].streams[0].active && sessions[0].streams[1].active);
    // Teardown must not allow streamConnectionID/nonces to be reused.
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==kStateErr);
    descriptions[0].id=4;
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==0);
    cp_media_teardown((void *)2,NULL,0);
    assert(sessions[0].retired);
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==kStateErr);
    cp_media_forget((void *)1);
    assert(!sessions[0].owner);
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==0);
    reset();streams_present=0;
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==0);
    assert(sessions[0].owner && !sessions[0].used_count);
    reset();
    for(uint64_t id=1;id<=HISTORY;++id) {
        descriptions[0].id=id;
        assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==0);
        cp_media_teardown((void *)2,&request,0);
    }
    /* Duplicate ID within the rolling HISTORY window is still rejected. */
    descriptions[0].id=HISTORY;
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==kStateErr);
    /* Fresh ID beyond HISTORY evicts the oldest entry and succeeds (no 8-minute cap). */
    descriptions[0].id=HISTORY+1;
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==0);
    cp_media_teardown((void *)2,&request,0);
    descriptions[0].id=HISTORY+2;
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==0);
    cp_media_teardown((void *)2,&request,0);
    reset();
    for(uintptr_t i=1;i<=SESSIONS;++i)
        assert(cp_media_prepare((void *)i,(void *)(i+SESSIONS),&request,(void *)30)==0);
    assert(cp_media_prepare((void *)31,(void *)32,&request,(void *)33)==kStateErr);
#ifdef CARPLAY_WIRELESS_ALT
    /* Wireless mode enables media and AltScreen by default without extra flags;
     * explicit "=0" disables them, and wired/unset mode keeps them disabled. */
    unsetenv("CP_WIRELESS_MEDIA");
    unsetenv("CP_WIRELESS_ALT");
    unsetenv("CP_WIRELESS_ALT_QEMU");
    setenv("CARPLAY_DIO_OWNER_MODE","wireless",1);
    assert(cp_media_enabled() && cp_media_alt_available());
    setenv("CP_WIRELESS_ALT","0",1);
    assert(!cp_media_alt_available());
    unsetenv("CP_WIRELESS_ALT");
    assert(cp_media_alt_available());
    reset();descriptions[0].type=111;
    assert(!cp_media_prepare((void *)1,(void *)2,&request,(void *)3));
    uint8_t claimed[32];memset(claimed,0xa5,sizeof(claimed));
    assert(cp_media_alt_claim((void *)2,2,claimed)==kStateErr);
    for(unsigned i=0;i<32;++i)assert(!claimed[i]);
    memset(sessions[0].streams[3].read_key,0x5a,32);
    assert(!cp_media_alt_claim((void *)2,1,claimed));
    for(unsigned i=0;i<32;++i)assert(claimed[i]==0x5a);
    assert(cp_media_alt_claim((void *)2,1,claimed)==kStateErr);
    for(unsigned i=0;i<32;++i)assert(!claimed[i]);
    cp_media_teardown((void *)2,&request,0);
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==kStateErr);
    descriptions[0].id=2;
    assert(!cp_media_prepare((void *)1,(void *)2,&request,(void *)3));
    cp_media_teardown((void *)2,NULL,0);
    assert(cp_media_alt_claim((void *)2,2,claimed)==kStateErr);
    reset();descriptions[0].type=111;encrypted=0;
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==kStateErr);
    reset();descriptions[0].type=111;derive_fail_call=3;
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==kAuthenticationErr);
    assert(!sessions[0].owner);
    setenv("CARPLAY_DIO_OWNER_MODE","wired",1);
    assert(!cp_media_alt_available());
    reset();descriptions[0].type=111;
    assert(cp_media_prepare((void *)1,(void *)2,&request,(void *)3)==kUnsupportedErr);
    unsetenv("CP_WIRELESS_ALT");unsetenv("CARPLAY_DIO_OWNER_MODE");
    unsetenv("CP_WIRELESS_MEDIA");
    puts("paired111: authenticated admission, one key claim, rollback and nonce reuse rejection PASS");
#endif
    {
        int sock_fd=socket(AF_INET,SOCK_STREAM,0);
        assert(sock_fd>2);
        int small=16384;
        (void)setsockopt(sock_fd,SOL_SOCKET,SO_RCVBUF,&small,sizeof(small));
        memset(native_session,0,sizeof(native_session));
        cp210_set(native_session,S_SCREEN_LISTEN,(uint32_t)sock_fd);
        reset();
        descriptions[0]=(struct object){1,110,10,0,0};
        assert(cp_media_prepare((void *)1,main_session,&request,(void *)3)==0);
        hook_setup_ctx_t setup110={0};setup110.session=main_session;setup110.response=&request;
        cp_media_setup_response(&setup110);
        int rcvbuf=0;socklen_t rcvlen=sizeof(rcvbuf);
        assert(getsockopt(sock_fd,SOL_SOCKET,SO_RCVBUF,&rcvbuf,&rcvlen)==0 && rcvbuf>=SCREEN_RCVBUF_BYTES);
        close(sock_fd);
        cp_media_teardown(main_session,NULL,0);
        cp_media_forget((void *)1);
    }
    {
        /* Unblocking a silent 110 screen TCP reader during teardown / peer deadline. */
        int sv[2]={-1,-1};
        assert(socketpair(AF_UNIX,SOCK_STREAM,0,sv)==0 && sv[0]>2 && sv[1]>2);
        reset();
        descriptions[0]=(struct object){1,110,11,0,0};
        assert(cp_media_prepare((void *)1,main_session,&request,(void *)3)==0);
        struct screen_reader r={.session=main_session,.sock_fd=sv[0]};
        pthread_mutex_lock(&screen_readers_lock);
        assert(!readers[0]);
        readers[0]=&r;
        pthread_mutex_unlock(&screen_readers_lock);
        /* Unrelated or NULL session must not touch the socket. */
        assert(cp_media_shutdown_screen(NULL)==0);
        cp_media_teardown_request((void *)99,NULL,0);
        assert(r.sock_fd==sv[0]);
        /* Full teardown shuts down sv[0] immediately and clears r.sock_fd idempotently. */
        cp_media_teardown_request(main_session,NULL,0);
        assert(r.sock_fd==-1);
        assert(cp_media_shutdown_screen(main_session)==0);
        char byte=0;
        assert(recv(sv[0],&byte,1,0)<=0);
        /* Selective type=110 teardown also wakes an active screen reader. */
        close(sv[0]);close(sv[1]);
        assert(socketpair(AF_UNIX,SOCK_STREAM,0,sv)==0 && sv[0]>2 && sv[1]>2);
        r.sock_fd=sv[0];
        cp_media_teardown_request(main_session,&request,0);
        assert(r.sock_fd==-1);
        assert(recv(sv[0],&byte,1,0)<=0);
        pthread_mutex_lock(&screen_readers_lock);
        readers[0]=NULL;
        pthread_mutex_unlock(&screen_readers_lock);
        close(sv[0]);close(sv[1]);
        cp_media_teardown(main_session,NULL,0);
        cp_media_forget((void *)1);
        puts("wireless110: teardown/deadline shuts down screen socket immediately PASS");
    }
    puts("wireless media contract: types, authentication, formats, rollback, nonce reuse and teardown PASS");
    return 0;
}
