/* Real framework boundary and file parser. Module callbacks stand in for
 * their independently tested RGI/vehicle/decoder consumers. No USB framing. */
#define ENABLE_LOGGING 0
#include "../hook/framework/hook_framework.c"
#include "../hook/coverart/coverart_stream.h"
#include <assert.h>
static unsigned messages,files,identifies,resyncs,resync_saw_rgd;
static coverart_stream_t artwork;
static size_t identify(hook_context_t *ctx,uint8_t *p,size_t n,size_t cap) {
    iap2_tlv_t comp;
    (void)cap;
    ++identifies;
    if(n>=6&&iap2_find_tlv(p+6,n-6,30,&comp)) {
        ctx->identify_patched=true;
        ctx->rgd_component_valid=true;ctx->rgd_component_id=16;
    } else {
        ctx->rgd_component_valid=false;
    }
    return n;
}
static void on_state(hook_context_t *ctx,int event,void *data) {
    (void)data;
    if(event==HOOK_EVENT_RESYNC) {
        ++resyncs;
        if(ctx&&ctx->rgd_component_valid)++resync_saw_rgd;
    }
}
static bool received(hook_context_t *ctx,const iap2_frame_t *frame) {
    assert(ctx->direction==MSG_DIR_INCOMING&&ctx->raw_len==frame->frame_len);++messages;return false;
}
static void file(const uint8_t *p,size_t n) {
    uint8_t *image=NULL;size_t length=0;
    coverart_stream_file(&artwork,p,n,&image,&length);
    if(image){assert(length==9&&!memcmp(image,"\x89PNG\r\n\x1a\n!",9));++files;free(image);}
}
static const hook_module_def_t module={.name="boundary-oracle",.on_identify=identify,.on_state=on_state,.on_message=received,.on_file_transfer=file};
const hook_module_def_t *const hook_module_table[]={&module};
const size_t hook_module_table_count=1;
hook_result_t bus_init(void){return HOOK_OK;}
void bus_shutdown(void){}
static void nmea(char *out,const char *body) {
    unsigned checksum=0;for(const char *p=body;*p;++p)checksum^=(unsigned char)*p;
    snprintf(out,161,"$%s*%02X",body,checksum);
}
static pthread_mutex_t mock_iap_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t mock_iap_cond = PTHREAD_COND_INITIALIZER;
static int mock_iap_refs, mock_iap_calls, mock_iap_rc_count;
static int mock_iap_rcs[8];
static int mock_iap_addref(void *obj) {
    (void)obj;
    pthread_mutex_lock(&mock_iap_lock);
    ++mock_iap_refs;
    pthread_mutex_unlock(&mock_iap_lock);
    return 0;
}
static int mock_iap_release(void *obj) {
    (void)obj;
    pthread_mutex_lock(&mock_iap_lock);
    --mock_iap_refs;
    pthread_cond_broadcast(&mock_iap_cond);
    pthread_mutex_unlock(&mock_iap_lock);
    return 0;
}
static int mock_iap_send(void *obj, int sess, const void *buf, int len) {
    int rc = 0;
    (void)obj; (void)sess; (void)buf; (void)len;
    pthread_mutex_lock(&mock_iap_lock);
    if (mock_iap_calls < mock_iap_rc_count) rc = mock_iap_rcs[mock_iap_calls];
    ++mock_iap_calls;
    pthread_cond_broadcast(&mock_iap_cond);
    pthread_mutex_unlock(&mock_iap_lock);
    return rc;
}
static void wait_mock_iap(int min_calls) {
    struct timespec dl;
    inject_deadline_after_ms(&dl, 2000L);
    pthread_mutex_lock(&mock_iap_lock);
    while (mock_iap_calls < min_calls || mock_iap_refs != 0) {
        if (pthread_cond_timedwait(&mock_iap_cond, &mock_iap_lock, &dl) == ETIMEDOUT) break;
    }
    pthread_mutex_unlock(&mock_iap_lock);
}
static void test_wired_inject_rc13_retry(void) {
    int dummy_iap = 0;
    uint8_t applinks[] = { 0x40, 0x40, 0, 6, 0xAD, 0x00 };
    setenv("CARPLAY_DIO_OWNER_MODE", "wired", 1);
    ensure_fw_lock_init();
    pthread_mutex_lock(&g_fw.lock);
    g_fw.initialized = true;
    g_fw.shutting_down = false;
    g_fw.cinemo_iap = &dummy_iap;
    g_fw.cinemo_iap_owner_pid = (int)getpid();
    g_fw.real_iap_addref = mock_iap_addref;
    g_fw.real_iap_release = mock_iap_release;
    g_fw.real_iap_send_iap2 = mock_iap_send;
    inject_note_link(&g_fw.ctx.inject, 1);
    g_fw.ctx.inject.valid = true;
    pthread_mutex_unlock(&g_fw.lock);

    /* Post-auth window: rc=13 twice then rc=0 -> worker retries and succeeds. */
    pthread_mutex_lock(&mock_iap_lock);
    mock_iap_calls = 0; mock_iap_refs = 0; mock_iap_rc_count = 3;
    mock_iap_rcs[0] = 13; mock_iap_rcs[1] = 13; mock_iap_rcs[2] = 0;
    pthread_mutex_unlock(&mock_iap_lock);
    assert(hook_inject_frame(applinks, sizeof(applinks)) == HOOK_OK);
    wait_mock_iap(3);
    assert(mock_iap_calls == 3 && mock_iap_refs == 0);

    /* Mid-session disconnect: rc=13 AFTER a successful send on the same gen does NOT retry. */
    pthread_mutex_lock(&mock_iap_lock);
    mock_iap_calls = 0; mock_iap_rc_count = 2;
    mock_iap_rcs[0] = 13; mock_iap_rcs[1] = 0;
    pthread_mutex_unlock(&mock_iap_lock);
    assert(hook_inject_frame(applinks, sizeof(applinks)) == HOOK_OK);
    wait_mock_iap(1);
    struct timespec pause = { 0, 80000000L };
    nanosleep(&pause, NULL);
    assert(mock_iap_calls == 1 && mock_iap_refs == 0);

    /* Shutdown interrupts rc=13 backoff immediately without waiting for full retry budget. */
    pthread_mutex_lock(&g_fw.lock);
    inject_note_link(&g_fw.ctx.inject, 2);
    g_fw.ctx.inject.valid = true;
    pthread_mutex_unlock(&g_fw.lock);
    pthread_mutex_lock(&mock_iap_lock);
    mock_iap_calls = 0; mock_iap_rc_count = 5;
    mock_iap_rcs[0] = 13; mock_iap_rcs[1] = 13; mock_iap_rcs[2] = 13; mock_iap_rcs[3] = 13; mock_iap_rcs[4] = 13;
    pthread_mutex_unlock(&mock_iap_lock);
    assert(hook_inject_frame(applinks, sizeof(applinks)) == HOOK_OK);
    wait_mock_iap(1);
    inject_worker_shutdown();
    assert(g_inject_exited && mock_iap_calls >= 1 && mock_iap_calls <= 2 && mock_iap_refs == 0);
}
int main(void) {
    uint8_t begin_rfcomm[]={0x40,0x40,0,6,0x1d,1};
    uint8_t begin_bad_rgd[]={0x40,0x40,0,16,0x1d,1,0,10,0,30,0,6,0,0,0,17};
    uint8_t begin_trunc_rgd[]={0x40,0x40,0,14,0x1d,1,0,10,0,30,0,6,0,0};
    uint8_t begin_dup_rgd[]={0x40,0x40,0,22,0x1d,1,0,16,0,30,0,6,0,0,0,16,0,6,0,0,0,16};
    uint8_t begin_bad_sub2[]={0x40,0x40,0,21,0x1d,1,0,15,0,30,0,6,0,0,0,16,0,5,0,2,0x10};
    uint8_t begin[]={0x40,0x40,0,20,0x1d,1,0,4,0,22,0,10,0,30,0,6,0,0,0,16};
    uint8_t location[]={0x40,0x40,0,10,0xff,0xfa,0,4,0,1};
    uint8_t stop[]={0x40,0x40,0,6,0xff,0xfc},out[512];
    setenv("CP_SI_EPOCH","1",1);setenv("CARPLAY_DIO_OWNER_MODE","wired",1);
    assert(wireless_iap2_receive(0,begin,sizeof(begin))<0);
    setenv("CARPLAY_DIO_OWNER_MODE","wireless",1);
    assert(wireless_iap2_receive(1,location,sizeof(location))<0);
    assert(wireless_iap2_receive(0,begin_bad_rgd,sizeof(begin_bad_rgd))<0);
    assert(wireless_iap2_receive(0,begin_trunc_rgd,sizeof(begin_trunc_rgd))<0);
    assert(wireless_iap2_receive(0,begin_dup_rgd,sizeof(begin_dup_rgd))<0);
    assert(wireless_iap2_receive(0,begin_bad_sub2,sizeof(begin_bad_sub2))<0);
    /* First BEGIN from BT RFCOMM omits TLV 30 (RGD): accepted, RGD deferred. */
    assert(wireless_iap2_receive(0,begin_rfcomm,sizeof(begin_rfcomm))==1);
    assert(identifies==1&&resyncs==0&&!hook_is_ready());
    /* Second BEGIN from Wi-Fi tunnel carries TLV 22+30: re-runs on_identify BEFORE RESYNC. */
    assert(wireless_iap2_receive(0,begin,sizeof(begin))==1&&hook_is_ready());
    assert(identifies==2&&resyncs==1&&resync_saw_rgd==1);
    /* Drain 0x5000 queued by RESYNC. */
    { int s=wireless_iap2_outgoing(out,sizeof(out)); iap2_frame_t f;
      assert(s==150&&iap2_find_frame(out,(size_t)s,&f)&&f.msgid==0x5000); }
    assert(!wireless_iap2_outgoing(out,sizeof(out)));
    assert(wireless_iap2_receive(1,location,sizeof(location))==1&&messages==1);
    uint8_t now_playing[]={0x40,0x40,0,6,0x50,1};
    assert(wireless_iap2_receive(1,now_playing,sizeof(now_playing))==1&&messages==2);
    uint8_t comm[]={0x40,0x40,0,6,0x41,0x58};
    uint8_t power[]={0x40,0x40,0,6,0xae,0x01};
    uint8_t big_list[5000]={0x40,0x40,(uint8_t)(5000>>8),(uint8_t)(5000&0xff),0x41,0x71};
    assert(wireless_iap2_receive(1,comm,sizeof(comm))==1&&messages==3);
    assert(wireless_iap2_receive(1,power,sizeof(power))==1&&messages==4);
    assert(wireless_iap2_receive(1,big_list,sizeof(big_list))==1&&messages==5);
    char sentence[161];nmea(sentence,"GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,");
    assert(wireless_iap2_nmea(sentence,strlen(sentence))==1);
    int size=wireless_iap2_outgoing(out,sizeof(out));iap2_frame_t parsed;iap2_tlv_t text;
    assert(size>0&&iap2_find_frame(out,(size_t)size,&parsed)&&parsed.msgid==0xfffb);
    assert(iap2_find_tlv(parsed.payload,parsed.payload_len,0,&text)&&!strcmp((const char *)text.value,sentence));
    sentence[strlen(sentence)-1]^=1;assert(wireless_iap2_nmea(sentence,strlen(sentence))<0);
    nmea(sentence,"GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W");
    assert(!wireless_iap2_nmea(sentence,strlen(sentence))); /* not subscribed */
    assert(wireless_iap2_receive(1,stop,sizeof(stop))==1);
    nmea(sentence,"GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,");
    assert(!wireless_iap2_nmea(sentence,strlen(sentence)));
    uint8_t setup[10]={7,4},first[]={7,0x80,137,80,78,71},last[]={7,0x40,13,10,26,10,33};
    setup[9]=9;
    assert(wireless_iap2_receive(2,setup,sizeof(setup))==1);
    assert(wireless_iap2_receive(2,first,sizeof(first))==1&&!files);
    assert(wireless_iap2_receive(2,last,sizeof(last))==1&&files==1);
    uint8_t request[]={0x40,0x40,0,6,0x52,0};
    for(unsigned i=0;i<64;++i)assert(hook_inject_frame(request,sizeof(request))==HOOK_OK);
    assert(hook_inject_frame(request,sizeof(request))==HOOK_ERR_IO);
    for(unsigned i=0;i<64;++i)assert(wireless_iap2_outgoing(out,sizeof(out))==6);
    assert(!wireless_iap2_outgoing(out,sizeof(out)));
    /* Periodic GPS 0xFFFB filling all 64 slots must never block CMD_TEL / RGI control frames. */
    uint8_t gps[]={0x40,0x40,0,6,0xff,0xfb};
    uint8_t accept_call[]={0x40,0x40,0,6,0x41,0x5b};
    for(unsigned i=0;i<64;++i)assert(hook_inject_frame(gps,sizeof(gps))==HOOK_OK);
    assert(hook_inject_frame(gps,sizeof(gps))==HOOK_ERR_IO);
    assert(hook_inject_frame(accept_call,sizeof(accept_call))==HOOK_OK);
    int saw_accept=0;
    for(unsigned i=0;i<64;++i){
        size=wireless_iap2_outgoing(out,sizeof(out));
        assert(size==6&&iap2_find_frame(out,(size_t)size,&parsed));
        if(parsed.msgid==0x415b)saw_accept=1;
    }
    assert(saw_accept&&!wireless_iap2_outgoing(out,sizeof(out)));
    assert(wireless_iap2_receive(0,begin,sizeof(begin))==1);
    assert(identifies==3&&resyncs==2&&resync_saw_rgd==2&&hook_is_ready());
    size=wireless_iap2_outgoing(out,sizeof(out));
    assert(size==150&&iap2_find_frame(out,(size_t)size,&parsed)&&parsed.msgid==0x5000);
    assert(!wireless_iap2_outgoing(out,sizeof(out)));
    /* Subscribe GGA on tunnel, then transition tunnel -> RFCOMM (no TLV 22/30):
     * both RGD readiness and semantic_location must drop so no 0xFFFB leaks. */
    assert(wireless_iap2_receive(1,location,sizeof(location))==1);
    assert(wireless_iap2_receive(0,begin_rfcomm,sizeof(begin_rfcomm))==1);
    assert(identifies==4&&resyncs==3&&resync_saw_rgd==2&&!hook_is_ready());
    size=wireless_iap2_outgoing(out,sizeof(out));
    assert(size==150&&iap2_find_frame(out,(size_t)size,&parsed)&&parsed.msgid==0x5000);
    assert(!wireless_iap2_outgoing(out,sizeof(out)));
    nmea(sentence,"GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,");
    assert(!wireless_iap2_nmea(sentence,strlen(sentence)));
    unsigned random=47;
    for(unsigned i=0;i<20000;++i) {
        uint8_t mutation[sizeof(begin)];memcpy(mutation,begin,sizeof(begin));
        random=random*1664525+1013904223;unsigned index=random%sizeof(begin);
        random=random*1664525+1013904223;mutation[index]^=(uint8_t)(1+random%255);
        (void)wireless_iap2_receive(1,mutation,sizeof(mutation));
    }
    coverart_stream_dispose(&artwork);
    test_wired_inject_rc13_retry();
    puts("wireless semantic boundary: admission, CSM routing, FTS reassembly, real NMEA/checksum/subscription, bounded output, 20000 mutations and wired rc=13 retry PASS");
}
