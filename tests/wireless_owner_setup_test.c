#define ENABLE_LOGGING 0
#include "../hook/wireless/stock210_abi.h"
/* Only translate the ARM32 context pointers for this 64-bit host fixture. */
static int http_object, context_object, session_object;
static void *fixture_pointer(const void *p,size_t offset) {
    if(p==&http_object && offset==8)return &context_object;
    if(p==&context_object && offset==244)return &session_object;
    return NULL;
}
static int mock_writev_rc;
static int mock_record_calls;
static void *mock_record_session;
void test_on_record(void *session) { ++mock_record_calls; mock_record_session = session; }
#define cp210_ptr fixture_pointer
#define cp_iap_channel_on_record test_on_record
#include "../hook/wireless/wireless_hook.c"
#undef cp_iap_channel_on_record
#undef cp210_ptr
int cp_pair_writev(cp_pair_connection *c, struct iovec **vectors, int *count)
{
    (void)c; (void)vectors; (void)count;
    return mock_writev_rc;
}
#include <assert.h>
int run_media_contract_tests(void);
void *test_media_request(void);
void test_media_reset(void);
void test_media_encrypted(int);
int run_altscreen_owner_tests(void);
static int store_calls;
int cp_pair_store_open(const char *d,cp_pair_store **out) { (void)d;(void)out;++store_calls;return -1; }

int main(int argc,char **argv) {
    if(argc==2 && !strcmp(argv[1],"altscreen"))return run_altscreen_owner_tests();
    run_media_contract_tests();
    if(argc==2 && !strcmp(argv[1],"media"))return 0;
    const char *modes[]={NULL,"wired","wireless"};
    for(unsigned mode=0;mode<3;++mode)for(int media=0;media<2;++media)
    for(int initialized=0;initialized<2;++initialized)for(int verified=0;verified<2;++verified) {
        if(modes[mode])setenv("MHI2Q_DIO_OWNER_MODE",modes[mode],1);
        else unsetenv("MHI2Q_DIO_OWNER_MODE");
        setenv("MHI2Q_CP_WIRELESS_MEDIA",media?"1":"0",1);
        test_media_reset();test_media_encrypted(verified);
        memset(connections,0,sizeof(connections));enabled=initialized;
        if(initialized){connections[0].http=&http_object;connections[0].pair=(void *)3;}
        hook_setup_ctx_t setup={0};setup.session=&session_object;setup.request=test_media_request();
        wireless_setup(&setup);
        int expected=(mode==2 && media && !(initialized && verified))?-6709:0;
        assert(setup.result==expected);
        setup.result=-123;wireless_setup(&setup);assert(setup.result==-123);
    }
    // Initializing wired/unclaimed owners never opens a wireless pairing store.
    setenv("MHI2Q_CP_WIRELESS_PAIRING","1",1);
    for(int wired=0;wired<2;++wired) {
        if(wired)setenv("MHI2Q_DIO_OWNER_MODE","wired",1);
        else unsetenv("MHI2Q_DIO_OWNER_MODE");
        enabled=0;wireless_init();assert(!enabled && !store_calls);
    }
    // Wireless initialization works by default without MHI2Q_CP_WIRELESS_PAIRING=1
    // and still rejects a SETUP when pairing store open fails.
    unsetenv("MHI2Q_CP_WIRELESS_PAIRING");
    unsetenv("MHI2Q_CP_WIRELESS_MEDIA");
    setenv("MHI2Q_DIO_OWNER_MODE","wireless",1);
    setenv("MHI2Q_CP_PAIRING_DIR","/unused-test-store",1);
    memset(connections,0,sizeof(connections));wireless_init();
    assert(!enabled && store_calls==1);
    hook_setup_ctx_t failed={0};failed.session=&session_object;
    wireless_setup(&failed);assert(failed.result==-6709);
    // Explicit "=0" opts out of wireless pairing init.
    setenv("MHI2Q_CP_WIRELESS_PAIRING","0",1);
    wireless_init();assert(!enabled && store_calls==1);
    unsetenv("MHI2Q_CP_WIRELESS_PAIRING");

    // Encrypted RECORD response completion must trigger cp_iap_channel_on_record from wireless_write:
    // 1) Non-200 response cancels pending RECORD; 2) EWOULDBLOCK holds until final 0 completion;
    // 3) Fatal write error cancels without firing.
    test_media_encrypted(1);
    memset(connections,0,sizeof(connections));
    connections[0].http=&http_object;
    connections[0].fd=42;
    connections[0].pair=(void *)3;
    connections[0].record_pending_session=&session_object;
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
    connections[0].record_pending_session=&session_object;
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
        assert(mock_record_calls==1 && mock_record_session==&session_object);
        assert(connections[0].record_pending_session==NULL && connections[0].record_pending_state==0);
    }
    connections[0].record_pending_session=&session_object;
    connections[0].record_pending_state=1;
    {
        char ok_resp[]="HTTP/1.1 200 OK\r\n\r\n";
        struct iovec iov={ .iov_base=ok_resp, .iov_len=sizeof(ok_resp)-1 };
        struct iovec *vecs=&iov; int cnt=1, wres=-1;
        mock_writev_rc=EPIPE;
        assert(wireless_write(42,&vecs,&cnt,&wres)==1 && wres==EPIPE);
        assert(mock_record_calls==1 && connections[0].record_pending_session==NULL);
    }
    puts("wireless owner SETUP: mode/flags/init/verification matrix, encrypted RECORD write completion, and init failure PASS");
    return 0;
}
