#define ENABLE_LOGGING 0
#include "../hook/wireless/stock210_abi.h"
/* Only translate the ARM32 context pointers for this 64-bit host fixture. */
static int http_object, context_object;
static uint8_t session_object[1024];
/* HTTP request and response of the pairing gate cases. */
static uint8_t gate_request[8400], gate_response[8400];
static const char *gate_method="", *gate_path="";
static void *fixture_pointer(const void *p,size_t offset) {
    if(p==&http_object && offset==CP210_CNX_RESPONSE)return gate_response;
    if(p==gate_request && offset==CP210_MSG_METHOD_PTR)return (void *)gate_method;
    if(p==gate_request && offset==CP210_MSG_PATH_PTR)return (void *)gate_path;
    if(p==&http_object && offset==8)return &context_object;
    if(p==&context_object && offset==244)return session_object;
    return NULL;
}
static int mock_writev_rc;
void test_media_write_result(int rc) { mock_writev_rc = rc; }
static int mock_read_msg_rc;
static int mock_read_msg_calls;
static int mock_writev_calls;
static int mock_record_calls;
static void *mock_record_session;
void test_on_record(void *session) { ++mock_record_calls; mock_record_session = session; }
/* Response helpers that the hook looks up in the stock libairplay. */
#include <dlfcn.h>
static int gate_status, gate_sent;
static int stock_init_response(void *header,const char *protocol,int status,const char *reason)
{ (void)header;(void)protocol;(void)reason;gate_status=status;return 0; }
static int stock_set_body(void *m,const char *type,const void *body,size_t n)
{ (void)m;(void)type;(void)body;(void)n;return 0; }
static int stock_set_field(void *header,const char *name,const char *format,...)
{ (void)header;(void)name;(void)format;return 0; }
/* Only the pairing header is present, as "X-Apple-HKP: 0". */
static int stock_scan(const void *header,size_t n,const char *name,const char *format,...)
{ (void)header;(void)n;(void)format;return !strcmp(name,"X-Apple-HKP"); }
static int stock_send(void *http) { (void)http;++gate_sent;return 0; }
static void *stock_lookup(void *scope,const char *name) {
    if(!strcmp(name,"HTTPHeader_InitResponse"))return (void *)stock_init_response;
    if(!strcmp(name,"HTTPMessageSetBody"))return (void *)stock_set_body;
    if(!strcmp(name,"HTTPHeader_SetField"))return (void *)stock_set_field;
    if(!strcmp(name,"HTTPScanFHeaderValue"))return (void *)stock_scan;
    if(!strcmp(name,"HTTPConnectionSendResponse"))return (void *)stock_send;
    return dlsym(scope,name);
}
#define dlsym stock_lookup
#define cp210_ptr fixture_pointer
#define cp_iap_channel_on_record test_on_record
#include "../hook/wireless/wireless_hook.c"
#undef cp_iap_channel_on_record
#undef cp210_ptr
#undef dlsym
int cp_pair_writev(cp_pair_connection *c, struct iovec **vectors, int *count)
{
    (void)c; (void)vectors; (void)count;
    ++mock_writev_calls;
    return mock_writev_rc;
}
int cp210_read_message(cp_pair_connection *c, void *message)
{
    (void)c;
    ++mock_read_msg_calls;
    if (mock_read_msg_rc == 0 && message) {
        const char ok[] = "HTTP/1.1 200 OK\r\n\r\n";
        memcpy((uint8_t *)message + CP210_MSG_HEADER, ok, sizeof(ok) - 1u);
        cp210_set(message, CP210_MSG_HEADER_LENGTH, (uint32_t)(sizeof(ok) - 1u));
    }
    return mock_read_msg_rc;
}
static int exchange_calls;
int cp_pair_exchange(cp_pair_connection *c,int verify,const void *in,size_t n,
                     uint8_t **out,size_t *out_n,int *done)
{ (void)c;(void)verify;(void)in;(void)n;(void)out;(void)out_n;(void)done;++exchange_calls;return 0; }
#include <assert.h>
int run_media_contract_tests(void);
void *test_media_request(void);
void test_media_reset(void);
void test_media_encrypted(int);
void test_media_register_event_fd(int fd);
void test_media_arm_stalled_event(int fd, void *session, uint64_t age_ms, uint64_t write_ms);
void test_media_screen_socket(void *session, int fd);
void test_media_clear_event_fd(void);
void test_media_event_lock(int acquire);
int run_altscreen_owner_tests(void);

struct event_lock_test {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int done;
    int event_fd;
};
static void *event_io_under_held_wireless_lock(void *arg)
{
    struct event_lock_test *t = (struct event_lock_test *)arg;
    char req[] = "POST /command HTTP/1.1\r\nContent-Length: 0\r\n\r\n";
    struct iovec iov = { .iov_base = req, .iov_len = sizeof(req) - 1u };
    struct iovec *vecs = &iov;
    int cnt = 1, wres = -1, rres = -1;
    uint8_t msg[8400];
    memset(msg, 0, sizeof(msg));
    /* First write returns EWOULDBLOCK, second completes, then read returns 200 OK. */
    mock_writev_rc = EWOULDBLOCK;
    assert(wireless_write(t->event_fd, &vecs, &cnt, &wres) == 1 && wres == EWOULDBLOCK);
    mock_writev_rc = 0;
    assert(wireless_write(t->event_fd, &vecs, &cnt, &wres) == 1 && wres == 0);
    mock_read_msg_rc = EWOULDBLOCK;
    assert(wireless_read(t->event_fd, msg, &rres) == 1 && rres == EWOULDBLOCK);
    mock_read_msg_rc = 0;
    assert(wireless_read(t->event_fd, msg, &rres) == 1 && rres == 0);
    pthread_mutex_lock(&t->mu);
    t->done = 1;
    pthread_cond_signal(&t->cv);
    pthread_mutex_unlock(&t->mu);
    return NULL;
}
static int store_calls;
int cp_pair_store_open(const char *d,cp_pair_store **out) { (void)d;(void)out;++store_calls;return -1; }

/* HTTP status sent by the hook, or 0 when the request goes on to stock. */
static int gate(const char *method,const char *path,uint32_t body) {
    int result=-1;
    gate_method=method;gate_path=path;gate_status=0;gate_sent=0;
    cp210_set(gate_request,CP210_MSG_METHOD_LENGTH,method?(uint32_t)strlen(method):0u);
    cp210_set(gate_request,CP210_MSG_PATH_LENGTH,path?(uint32_t)strlen(path):0u);
    cp210_set(gate_request,CP210_MSG_BODY_OFFSET,body);
    if(!wireless_request(&http_object,gate_request,&result)) {
        assert(!gate_sent);return 0;
    }
    assert(gate_sent==1 && result==0);return gate_status;
}
static void run_pairing_gate_tests(void) {
    char tok[65];
    sanitize_log_token(tok,sizeof(tok),NULL,0); assert(!strcmp(tok,""));
    sanitize_log_token(tok,sizeof(tok),NULL,10); assert(!strcmp(tok,""));
    sanitize_log_token(tok,sizeof(tok),"GET\r\n\x1b[31m\x7f",11u);
    assert(!strcmp(tok,"GET???[31m?"));
    char long_in[80]; memset(long_in,'A',sizeof(long_in));
    sanitize_log_token(tok,sizeof(tok),long_in,sizeof(long_in));
    assert(strlen(tok)==64 && tok[0]=='A' && tok[63]=='A');
    static const struct { const char *method,*path;uint32_t body; } others[]={
        {"GET","/info",1},{"POST","/info",0},{"POST","/info",42},
        {"GET","/INFO",0},{"GET","/x/info",0},{"GET","/info/",0},{"get","/info",0},
        {"GET","/log",0},{"GET","/logs",0},{"GET","/",0},{"GET","",0},
        {"POST","/auth-setup",33},{"POST","/command",42},{"POST","/feedback",0},
        {"POST","/diag-info",0},{"POST","/x/pair-setup",6},{"POST","/x/pair-verify",6},
        {"OPTIONS","*",0},{"GET_PARAMETER","/1",0},{"SET_PARAMETER","/1",4},
        {"RECORD","/1",0},{"FLUSH","/1",0},{"TEARDOWN","/1",0},{"ANNOUNCE","/1",9},{"","",0}};
    memset(connections,0,sizeof(connections));
    connections[0].http=&http_object;connections[0].fd=42;connections[0].pair=(void *)3;
    /* Unpaired: only the bridge's readiness probe reaches stock. */
    test_media_encrypted(0);admission_closed=0;
    assert(gate("GET","/info",0)==0 && !connections[0].refusal_logged);
    assert(gate(NULL,NULL,0)==403 && connections[0].refusal_logged==1);
    for(size_t i=0;i<sizeof(others)/sizeof(others[0]);++i)
        assert(gate(others[i].method,others[i].path,others[i].body)==403);
    assert(gate("SETUP","/1",9)==403);
    /* A refusal does not lock the connection: pairing and the probe still run. */
    assert(!exchange_calls);
    assert(gate("POST","/pair-setup",6)==200 && gate("POST","/pair-verify",6)==200);
    assert(exchange_calls==2);
    assert(gate("GET","/info",0)==0);
    /* A draining receiver keeps its own answer to SETUP. */
    admission_closed=1;assert(gate("SETUP","/1",9)==503);admission_closed=0;
    /* Paired: everything goes to stock as before. */
    test_media_encrypted(1);
    for(size_t i=0;i<sizeof(others)/sizeof(others[0]);++i)
        assert(gate(others[i].method,others[i].path,others[i].body)==0);
    assert(gate("GET","/info",0)==0);
    memset(connections,0,sizeof(connections));
    puts("wireless pairing gate: unpaired requests refused, /info probe and paired requests forwarded PASS");
}

static unsigned mode_of(const char *path) {
    struct stat st;
    assert(!stat(path,&st));return st.st_mode & 0777;
}
static void test_tighten_private_dir(void) {
    char base[]="/tmp/pairing-dir-XXXXXX",dir[64],link[64],file[64];
    assert(mkdtemp(base));
    snprintf(dir,sizeof(dir),"%s/dir",base);
    snprintf(link,sizeof(link),"%s/link",base);
    snprintf(file,sizeof(file),"%s/file",base);
    assert(tighten_private_dir(dir)==-1);
    assert(!mkdir(dir,0700) && !chmod(dir,0755));
    // A symlink is refused and its target keeps its mode.
    assert(!symlink(dir,link));
    assert(tighten_private_dir(link)==-1 && mode_of(dir)==0755);
    assert(tighten_private_dir(dir)==0755 && mode_of(dir)==0700);
    assert(tighten_private_dir(dir)==0 && mode_of(dir)==0700);
    int fd=open(file,O_CREAT|O_WRONLY,0644);
    assert(fd>=0 && !close(fd) && !chmod(file,0644));
    assert(tighten_private_dir(file)==-1 && mode_of(file)==0644);
    assert(!unlink(file) && !unlink(link) && !rmdir(dir) && !rmdir(base));
}

int main(int argc,char **argv) {
    if(argc==2 && !strcmp(argv[1],"altscreen"))return run_altscreen_owner_tests();
    run_media_contract_tests();
    if(argc==2 && !strcmp(argv[1],"media"))return 0;
    test_tighten_private_dir();
    const char *modes[]={NULL,"wired","wireless"};
    for(unsigned mode=0;mode<3;++mode)for(int media=0;media<2;++media)
    for(int initialized=0;initialized<2;++initialized)for(int verified=0;verified<2;++verified) {
        if(modes[mode])setenv("CARPLAY_DIO_OWNER_MODE",modes[mode],1);
        else unsetenv("CARPLAY_DIO_OWNER_MODE");
        setenv("CP_WIRELESS_MEDIA",media?"1":"0",1);
        test_media_reset();test_media_encrypted(verified);
        memset(connections,0,sizeof(connections));enabled=initialized;
        if(initialized){connections[0].http=&http_object;connections[0].pair=(void *)3;}
        hook_setup_ctx_t setup={0};setup.session=session_object;setup.request=test_media_request();
        wireless_setup(&setup);
        int expected=(mode==2 && media && !(initialized && verified))?-6709:0;
        assert(setup.result==expected);
        setup.result=-123;wireless_setup(&setup);assert(setup.result==-123);
    }
    // Initializing wired/unclaimed owners never opens a wireless pairing store.
    setenv("CP_WIRELESS_PAIRING","1",1);
    for(int wired=0;wired<2;++wired) {
        if(wired)setenv("CARPLAY_DIO_OWNER_MODE","wired",1);
        else unsetenv("CARPLAY_DIO_OWNER_MODE");
        enabled=0;wireless_init();assert(!enabled && !store_calls);
    }
    // Wireless initialization works by default without CP_WIRELESS_PAIRING=1
    // and still rejects a SETUP when pairing store open fails.
    unsetenv("CP_WIRELESS_PAIRING");
    unsetenv("CP_WIRELESS_MEDIA");
    setenv("CARPLAY_DIO_OWNER_MODE","wireless",1);
    setenv("CP_PAIRING_DIR","/unused-test-store",1);
    memset(connections,0,sizeof(connections));wireless_init();
    assert(!enabled && store_calls==1);
    hook_setup_ctx_t failed={0};failed.session=session_object;
    wireless_setup(&failed);assert(failed.result==-6709);
    // Explicit "=0" opts out of wireless pairing init.
    setenv("CP_WIRELESS_PAIRING","0",1);
    wireless_init();assert(!enabled && store_calls==1);
    unsetenv("CP_WIRELESS_PAIRING");

    // Encrypted RECORD response completion must trigger cp_iap_channel_on_record from wireless_write:
    // 1) Non-200 response cancels pending RECORD; 2) EWOULDBLOCK holds until final 0 completion;
    // 3) Fatal write error cancels without firing.
    test_media_encrypted(1);
    memset(connections,0,sizeof(connections));
    connections[0].http=&http_object;
    connections[0].fd=42;
    connections[0].pair=(void *)3;
    connections[0].record_pending_session=session_object;
    connections[0].record_pending_state=1;
    mock_record_calls=0; mock_record_session=NULL;
    {
        char err_resp[]="RTSP/1.0 500 Internal Server Error\r\n\r\n";
        struct iovec iov={ .iov_base=err_resp, .iov_len=sizeof(err_resp)-1 };
        struct iovec *vecs=&iov; int cnt=1, wres=-1;
        mock_writev_rc=0;
        assert(wireless_write(42,&vecs,&cnt,&wres)==1 && wres==0);
        assert(mock_record_calls==0 && connections[0].record_pending_session==NULL);
    }
    connections[0].record_pending_session=session_object;
    connections[0].record_pending_state=1;
    {
        char ok_resp[]="RTSP/1.0 200 OK\r\nCSeq: 5\r\n\r\n";
        struct iovec iov={ .iov_base=ok_resp, .iov_len=sizeof(ok_resp)-1 };
        struct iovec *vecs=&iov; int cnt=1, wres=-1;
        mock_writev_rc=EWOULDBLOCK;
        assert(wireless_write(42,&vecs,&cnt,&wres)==1 && wres==EWOULDBLOCK);
        assert(mock_record_calls==0 && connections[0].record_pending_state==2);
        /* Retry with remaining tail bytes (no status line on retry chunk!) completes and fires once. */
        char tail[]="\r\n";
        iov.iov_base=tail; iov.iov_len=sizeof(tail)-1;
        mock_writev_rc=0;
        assert(wireless_write(42,&vecs,&cnt,&wres)==1 && wres==0);
        assert(mock_record_calls==1 && mock_record_session==session_object);
        assert(connections[0].record_pending_session==NULL && connections[0].record_pending_state==0);
    }
    connections[0].record_pending_session=session_object;
    connections[0].record_pending_state=1;
    {
        char ok_resp[]="HTTP/1.1 200 OK\r\n\r\n";
        struct iovec iov={ .iov_base=ok_resp, .iov_len=sizeof(ok_resp)-1 };
        struct iovec *vecs=&iov; int cnt=1, wres=-1;
        mock_writev_rc=EPIPE;
        assert(wireless_write(42,&vecs,&cnt,&wres)==1 && wres==EPIPE);
        assert(mock_record_calls==1 && connections[0].record_pending_session==NULL);
    }
    {
        /* Wireless Events fd I/O must NOT wait on wireless_hook.c's global lock
         * (held during wireless_setup / cp_media_prepare / pairing exchange).
         * Also verify Events fd precedence when a stale connections[] entry shares the fd. */
        struct event_lock_test et = {
            .mu = PTHREAD_MUTEX_INITIALIZER,
            .cv = PTHREAD_COND_INITIALIZER,
            .done = 0,
            .event_fd = 99
        };
        connections[1].http = &http_object;
        connections[1].fd = et.event_fd;
        connections[1].pair = (void *)3;
        test_media_register_event_fd(et.event_fd);
        mock_writev_calls = 0;
        mock_read_msg_calls = 0;
        pthread_mutex_lock(&lock);
        pthread_t th;
        assert(pthread_create(&th, NULL, event_io_under_held_wireless_lock, &et) == 0);
        struct timespec dl;
        assert(clock_gettime(CLOCK_REALTIME, &dl) == 0);
        dl.tv_sec += 2;
        pthread_mutex_lock(&et.mu);
        while (!et.done) {
            int err = pthread_cond_timedwait(&et.cv, &et.mu, &dl);
            if (err == ETIMEDOUT) break;
            assert(err == 0);
        }
        int completed = et.done;
        pthread_mutex_unlock(&et.mu);
        pthread_mutex_unlock(&lock);
        assert(pthread_join(th, NULL) == 0);
        test_media_clear_event_fd();
        memset(&connections[1], 0, sizeof(connections[1]));
        pthread_cond_destroy(&et.cv);
        pthread_mutex_destroy(&et.mu);
        assert(completed && "wireless Events I/O blocked on wireless_hook global lock");
        assert(mock_writev_calls == 2 && mock_read_msg_calls == 2);
        puts("wireless events isolation: Events read/write bypass held wireless_hook global lock PASS");
    }
    {
        /* receiver_on_queue(op=5) Events stall recovery:
         * 1) Pre-RECORD (started=0) must NOT trigger Events recovery.
         * 2) A slow write must leave time for a reply.
         * 3) A stalled reply must close all three sockets with live timing. */
        int ctrl_sp[2] = { -1, -1 };
        int ev_sp[2] = { -1, -1 };
        int screen_sp[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, ctrl_sp) == 0);
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, ev_sp) == 0);
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, screen_sp) == 0);
        memset(session_object, 0, sizeof(session_object));
        memset(connections, 0, sizeof(connections));
        connections[0].http = &http_object;
        connections[0].fd = ctrl_sp[0];
        connections[0].pair = (void *)3;
        test_media_encrypted(1);
        test_media_screen_socket(session_object, screen_sp[0]);
        test_media_arm_stalled_event(ev_sp[0], session_object, CP_EVENTS_RECOVERY_MS + 1000u, 0);
        /* Pre-RECORD: started == 0 -> must not shut down control or events. */
        struct receiver_operation op = { NULL, 5, -1 };
        session_object[702] = 0;
        receiver_on_queue(&op);
        assert(op.result == 5 && !connections[0].health.expired);
        /* 9.9s of send backpressure and 200ms of waiting for a reply. */
        session_object[702] = 1;
        cp210_set(session_object, 564, 100u);
        test_media_arm_stalled_event(ev_sp[0], session_object, CP_EVENTS_RECOVERY_MS + 100u,
                                     CP_EVENTS_RECOVERY_MS - 100u);
        receiver_on_queue(&op);
        assert(op.result == 7 && !connections[0].health.expired);
        char b = 0;
        assert(recv(screen_sp[1], &b, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
        assert(recv(ctrl_sp[1], &b, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
        assert(recv(ev_sp[1], &b, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
        uint8_t msg[8400] = {0};
        int result = -1;
        mock_read_msg_rc = 0;
        assert(wireless_read(ev_sp[0], msg, &result) && result == 0);
        /* A later command completed its write but has no reply for 11s. */
        test_media_arm_stalled_event(ev_sp[0], session_object, CP_EVENTS_RECOVERY_MS + 1000u, 0);
        cp210_set(session_object, 564, 101u);
        receiver_on_queue(&op);
        assert(op.result == 7 && connections[0].health.expired == 1);
        assert(recv(screen_sp[1], &b, 1, MSG_DONTWAIT) == 0);
        assert(recv(ctrl_sp[1], &b, 1, 0) == 0);
        assert(recv(ev_sp[1], &b, 1, 0) == 0);
        /* Subsequent op=5 with advancing timing must stay expired (latched once). */
        cp210_set(session_object, 564, 102u);
        receiver_on_queue(&op);
        assert(op.result == 7 && connections[0].health.expired == 1);
        test_media_clear_event_fd();
        test_media_screen_socket(NULL, -1);
        assert(close(screen_sp[0]) == 0 && close(screen_sp[1]) == 0);
        assert(close(ctrl_sp[0]) == 0 && close(ctrl_sp[1]) == 0);
        assert(close(ev_sp[0]) == 0 && close(ev_sp[1]) == 0);
        /* M2-a retry: when peer-health expires while event_lock is busy, op=5 must not
         * block, sets events_shutdown_pending=1, and shuts down events on the next op=5. */
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, ctrl_sp) == 0);
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, ev_sp) == 0);
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, screen_sp) == 0);
        test_media_screen_socket(session_object, screen_sp[0]);
        memset(session_object, 0, sizeof(session_object));
        memset(connections, 0, sizeof(connections));
        connections[0].http = &http_object;
        connections[0].fd = ctrl_sp[0];
        connections[0].pair = (void *)3;
        session_object[702] = 1;
        test_media_arm_stalled_event(ev_sp[0], session_object, CP_EVENTS_RECOVERY_MS + 100u,
                                     CP_EVENTS_RECOVERY_MS - 100u);
        /* Prime peer_health baseline, then backdate last_ms so peer_health expires now. */
        receiver_on_queue(&op);
        assert(!connections[0].health.expired);
        connections[0].health.last_ms -= CP_PEER_SILENT_MS + 1000u;
        test_media_event_lock(1);
        receiver_on_queue(&op);
        test_media_event_lock(0);
        assert(connections[0].health.expired == 1 && connections[0].events_shutdown_pending == 1);
        assert(recv(screen_sp[1], &b, 1, MSG_DONTWAIT) == 0);
        assert(recv(ctrl_sp[1], &b, 1, 0) == 0);
        /* Next op=5 retries and shuts down the events socket cleanly. */
        receiver_on_queue(&op);
        assert(connections[0].events_shutdown_pending == 0);
        assert(recv(ev_sp[1], &b, 1, 0) == 0);
        test_media_clear_event_fd();
        test_media_screen_socket(NULL, -1);
        assert(close(screen_sp[0]) == 0 && close(screen_sp[1]) == 0);
        assert(close(ctrl_sp[0]) == 0 && close(ctrl_sp[1]) == 0);
        assert(close(ev_sp[0]) == 0 && close(ev_sp[1]) == 0);
        puts("wireless events recovery: receiver_on_queue(op=5) closes stalled session once while timing stays live + EBUSY retry PASS");
    }
    run_pairing_gate_tests();
    puts("wireless owner SETUP: mode/flags/init/verification matrix, encrypted RECORD write completion, pairing directory mode, and init failure PASS");
    return 0;
}
