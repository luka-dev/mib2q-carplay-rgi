/* Stock210-only media adapters. See docs/wireless-carplay/STOCK210_MEDIA_CRYPTO_ABI.md.
 * All SDK objects remain private to pairing_sdk.c. Here CF objects are stock's.
 * This module is opt-in until the complete offline/media validation passes. */
#include "media.h"
#include "stock210_abi.h"
#include "audio_stream.h"
#include "mainhigh_control.h"
#include "iap_channel.h"
#include "../audio/buffered_wireless.h"
#include <strings.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <time.h>
#include <unistd.h>
#include <limits.h>

DEFINE_LOG_MODULE(WMEDIA);
#define SESSIONS 8
#ifdef CARPLAY_WIRELESS_ALT
#define STREAMS 4
#else
#define STREAMS 3
#endif
#define HISTORY 1024
#define FRAME_LIMIT (16u * 1024u * 1024u)

enum { S_EVENT_CLIENT=704, S_MAIN=720, S_ALT=2896, S_SCREEN=5140, S_SCREEN_LISTEN=5144,
       SCREEN_HEADER=72, SCREEN_AES_VALID=484,
       NET_MAGIC=0, NET_FD=4, NET_READ=20, NET_MAGIC_VALUE=0x6e736f63u,
       SCREEN_RCVBUF_BYTES=262144 };
struct media_stream {
    int active, type, wire_type;
    uint64_t id, generation, send_nonce, receive_nonce, audio_format;
    unsigned audio_latency_ms;
    uint16_t remote_control_port;
    int failed;
    uint8_t read_key[32], write_key[32];
    uint16_t send_sequence;
    int sequence_set, rcvbuf_tuned, peer_learned;
    cp_mainhigh_control *mh_ctrl;
};
struct media_session {
    void *owner, *session;
    uint64_t generation;
    int retired, timing_fd;
    uint8_t event_read[32], event_write[32];
    uint8_t aux106_key[32], aux107_key[32];
    int aux106_valid, aux107_valid;
    struct media_stream streams[STREAMS];
    uint64_t used[HISTORY];
    unsigned used_count, used_next;
};
static struct media_session sessions[SESSIONS];
static pthread_mutex_t media_lock = PTHREAD_MUTEX_INITIALIZER;
/* Fixed direction gates pin audio sidecars while I/O uses them. Registry
 * lookups never wait for I/O with media_lock held. Mutations take TX -> RX ->
 * media; data operations take only their direction -> media for revalidation.
 * Stock owns/join-cancels native workers before final context destruction. */
static pthread_mutex_t media_tx_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t media_rx_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t media_generation;
static void media_mutation_lock(void)
{
    pthread_mutex_lock(&media_tx_lock);
    pthread_mutex_lock(&media_rx_lock);
    pthread_mutex_lock(&media_lock);
}
static void media_mutation_unlock(void)
{
    pthread_mutex_unlock(&media_lock);
    pthread_mutex_unlock(&media_rx_lock);
    pthread_mutex_unlock(&media_tx_lock);
}
static pthread_mutex_t event_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { int used, fd; cp_pair_connection *transport; } events[SESSIONS];
static volatile int event_fds[SESSIONS] = { -1, -1, -1, -1, -1, -1, -1, -1 };
static volatile unsigned event_active_count;
static struct {
    int (*close_fn)(int);
    int (*http_client_create)(void **, int);
    int (*screen_set_sec)(void *, const void *, const void *);
    int (*screen_process)(void *, void *, int);
    int (*socket_recv_from)(int, void *, size_t, size_t *, void *, size_t, size_t *, uint64_t *, uint32_t *, char *);
    ssize_t (*sendto_fn)(int, const void *, size_t, int, const struct sockaddr *, socklen_t);
} libc;
static pthread_once_t libc_once = PTHREAD_ONCE_INIT;
static void resolve_libc(void)
{
    *(void **)(&libc.close_fn) = dlsym(RTLD_NEXT, "close");
    *(void **)(&libc.http_client_create) = dlsym(RTLD_NEXT, "HTTPClientCreateWithSocket");
    *(void **)(&libc.screen_set_sec) = dlsym(RTLD_NEXT, "AirPlayReceiverSessionScreen_SetSecurityInfo");
    *(void **)(&libc.screen_process) = dlsym(RTLD_NEXT, "AirPlayReceiverSessionScreen_ProcessFrames");
    *(void **)(&libc.socket_recv_from) = dlsym(RTLD_NEXT, "SocketRecvFrom");
    *(void **)(&libc.sendto_fn) = dlsym(RTLD_NEXT, "sendto");
}
static void erase(void *p, size_t n) { volatile uint8_t *b=p; while (n--) *b++=0; }
static void nonce_bytes(uint64_t value, uint8_t out[8])
{ unsigned i; for (i=0;i<8;++i) out[i]=(uint8_t)(value>>(8*i)); }

/* Stock CFLite only; none of these are namespaced 280 objects. */
static struct {
    void *(*string)(void *, const char *, unsigned);
    void (*release)(const void *);
    void *(*get)(const void *, const void *);
    uint32_t (*type)(const void *), (*dict_type)(void), (*array_type)(void);
    long (*count)(const void *);
    void *(*at)(const void *, long);
    int64_t (*integer)(void *, const void *, int *);
    void (*set_integer)(void *, const void *, int64_t);
    void (*remove)(void *, const void *);
    void *(*parse)(const void *, size_t, uint32_t, uint32_t, int *);
    void *(*serialize)(void *, const void *, long, long, void **);
    const uint8_t *(*bytes)(const void *);
    long (*length)(const void *);
    int (*body_length)(void *, size_t);
    int (*str_cstr)(const void *, char *, long, unsigned);
    int ready;
} cf;
static pthread_once_t cf_once = PTHREAD_ONCE_INIT;
static void resolve_cf(void)
{
#define RESOLVE(member,name) *(void **)(&cf.member)=dlsym(RTLD_NEXT,name); if (!cf.member) return
    RESOLVE(string,"CFStringCreateWithCString"); RESOLVE(release,"CFRelease");
    RESOLVE(get,"CFDictionaryGetValue"); RESOLVE(type,"CFGetTypeID");
    RESOLVE(dict_type,"CFDictionaryGetTypeID"); RESOLVE(array_type,"CFArrayGetTypeID");
    RESOLVE(count,"CFArrayGetCount"); RESOLVE(at,"CFArrayGetValueAtIndex");
    RESOLVE(integer,"CFDictionaryGetInt64"); RESOLVE(set_integer,"CFDictionarySetInt64");
    RESOLVE(remove,"CFDictionaryRemoveValue"); RESOLVE(parse,"CFCreateWithPlistBytes");
    RESOLVE(serialize,"CFPropertyListCreateData"); RESOLVE(bytes,"CFDataGetBytePtr");
    RESOLVE(length,"CFDataGetLength"); RESOLVE(body_length,"HTTPMessageSetBodyLength");
#undef RESOLVE
    *(void **)(&cf.str_cstr)=dlsym(RTLD_NEXT,"CFStringGetCString");
    cf.ready=1;
}
static void *key(const char *s) { return cf.string(NULL,s,0x08000100); }
static void *get(void *dict,const char *name)
{ if(!dict || cf.type(dict)!=cf.dict_type())return NULL; void *k=key(name), *v=k?cf.get(dict,k):NULL; if(k)cf.release(k); return v; }
static int64_t number(void *dict,const char *name,int *err)
{ if(!dict || cf.type(dict)!=cf.dict_type()){if(err)*err=kParamErr;return 0;} void *k=key(name); int64_t n=0; if(k){n=cf.integer(dict,k,err);cf.release(k);}else if(err)*err=kNoMemoryErr; return n; }
static void remove_key(void *dict,const char *name)
{ void *k=key(name); if(k){cf.remove(dict,k);cf.release(k);} }
static void set_number(void *dict,const char *name,int64_t n)
{ void *k=key(name); if(k){cf.set_integer(dict,k,n);cf.release(k);} }
static void *stream_array(void *dict)
{ void *a=get(dict,"streams"); return a && cf.type(a)==cf.array_type()?a:NULL; }
int cp_media_enabled(void)
{ return cp_wireless_feature_enabled("CP_WIRELESS_MEDIA"); }
int cp_media_available(void)
{ pthread_once(&cf_once,resolve_cf); return cp_media_enabled() && cf.ready; }
#ifdef CARPLAY_WIRELESS_ALT
int cp_media_alt_available(void)
{
    if (!cp_media_available()) return 0;
    if (!cp_wireless_feature_enabled("CP_WIRELESS_ALT")) return 0;
#ifdef CARPLAY_WIRELESS_ALT_QEMU
    if (!cp_wireless_feature_enabled("CP_WIRELESS_ALT_QEMU")) return 0;
#endif
    return 1;
}
#endif

int cp_media_normalize_setup(void *message)
{
    int err=0;
    void *dict, *data;
    pthread_once(&cf_once,resolve_cf);
    if(!cf.ready)return kUnsupportedErr;
    dict=cf.parse(cp210_ptr(message,CP210_MSG_BODY_PTR),cp210_get(message,CP210_MSG_BODY_OFFSET),
                  1,cf.dict_type(),&err);
    if(!dict)return err?err:kParamErr;
    /* Paired modern SETUP has no legacy MFi-SAP AES envelope. The stock
     * dispatcher sees the same request except for its obsolete AES fields. */
    remove_key(dict,"et"); remove_key(dict,"ekey"); remove_key(dict,"eiv");
    data=cf.serialize(NULL,dict,200,0,NULL);
    if(!data)err=kParamErr;
    else {
        long n=cf.length(data);
        if(n<0 || n>CP_PAIR_BODY_MAX)err=kParamErr;
        else {
            /* Preserve parsed URL/header pointers and pipelined extra bytes.
             * Only this dispatch's in-memory plist is replaced. */
            err=cf.body_length(message,(size_t)n);
            if(!err){
                memcpy(cp210_ptr(message,CP210_MSG_BODY_PTR),cf.bytes(data),(size_t)n);
                cp210_set(message,CP210_MSG_BODY_OFFSET,(uint32_t)n);
                cp210_set(message,CP210_MSG_CONTENT_LENGTH,(uint32_t)n);
                cp210_set(message,CP210_MSG_CONTENT_LENGTH+4,0);
            }
        }
        cf.release(data);
    }
    cf.release(dict);
    return err;
}
static struct media_session *find_session(void *session)
{ unsigned i;for(i=0;i<SESSIONS;++i)if(sessions[i].owner && sessions[i].session==session)return &sessions[i];return NULL; }
struct media_ticket {
    struct media_session *session;
    uint64_t generation, streams[STREAMS];
};
static struct media_ticket media_capture(void *identity,int owner)
{
    struct media_ticket t={0};
    pthread_mutex_lock(&media_lock);
    for(unsigned i=0;i<SESSIONS;++i)if(sessions[i].owner &&
        (owner?sessions[i].owner:sessions[i].session)==identity) {
        t.session=&sessions[i];t.generation=sessions[i].generation;
        for(unsigned j=0;j<STREAMS;++j)t.streams[j]=sessions[i].streams[j].generation;
        break;
    }
    pthread_mutex_unlock(&media_lock);return t;
}
/* media_lock held; static slots stay addressable even after their owner died. */
static int media_matches(struct media_ticket t)
{ return t.session && t.session->owner && t.session->generation==t.generation; }
uint64_t cp_media_audio_format(void *jitter)
{
    uint64_t format=0;
    unsigned i,j;
    pthread_mutex_lock(&media_lock);
    for(i=0;i<SESSIONS;++i)if(sessions[i].owner)for(j=0;j<2;++j)
        if(sessions[i].streams[j].active &&
           (uint8_t *)sessions[i].session+(j?S_ALT:S_MAIN)+32==(uint8_t *)jitter)
            format=sessions[i].streams[j].audio_format;
    pthread_mutex_unlock(&media_lock);
    return format;
}
unsigned cp_media_audio_latency(void *jitter)
{
    unsigned latency=0;
    unsigned i,j;
    pthread_mutex_lock(&media_lock);
    for(i=0;i<SESSIONS;++i)if(sessions[i].owner)for(j=0;j<2;++j)
        if(sessions[i].streams[j].active &&
           (uint8_t *)sessions[i].session+(j?S_ALT:S_MAIN)+32==(uint8_t *)jitter)
            latency=sessions[i].streams[j].audio_latency_ms;
    pthread_mutex_unlock(&media_lock);
    return latency;
}
int cp_media_audio_is_alt(void *jitter)
{
    int alt=0;
    unsigned i;
    pthread_mutex_lock(&media_lock);
    for(i=0;i<SESSIONS;++i)if(sessions[i].owner && sessions[i].streams[1].active &&
        (uint8_t *)sessions[i].session+S_ALT+32==(uint8_t *)jitter) {
        alt=1;
        break;
    }
    pthread_mutex_unlock(&media_lock);
    return alt;
}
static int slot_for(int type) {
#ifdef CARPLAY_WIRELESS_ALT
    if(type==111 && cp_media_alt_available())return 3;
#endif
    return type==100 || (type==102 && cp_wireless_audio_enabled())?0:type==101?1:type==110?2:-1;
}
#ifdef CARPLAY_WIRELESS_ALT
int cp_media_alt_claim(void *session, uint64_t connection_id, uint8_t key[32])
{
    int err=kStateErr;
    struct media_session *m;
    if(!key)return kParamErr;
    erase(key,32);
    if(!cp_media_alt_available())return kUnsupportedErr;
    pthread_mutex_lock(&media_lock);
    m=find_session(session);
    if(m && !m->retired && m->streams[3].active && !m->streams[3].failed &&
       connection_id && m->streams[3].id==connection_id) {
        memcpy(key,m->streams[3].read_key,32);
        /* Claim exactly once, even if the following socket setup fails. */
        m->streams[3].failed=1;
        err=0;
    }
    pthread_mutex_unlock(&media_lock);
    return err;
}
#endif
int cp_media_aux_claim(void *session, int type, uint8_t key[32])
{
    int err = kStateErr;
    struct media_session *m;
    if (!key) return kParamErr;
    erase(key, 32);
    pthread_mutex_lock(&media_lock);
    m = session ? find_session(session) : NULL;
    if (!m && !session) {
        for (unsigned i = 0; i < SESSIONS; ++i) {
            if (sessions[i].owner && !sessions[i].retired) {
                m = &sessions[i];
                break;
            }
        }
    }
    if (m && !m->retired) {
        if (type == 106 && m->aux106_valid) {
            memcpy(key, m->aux106_key, 32);
            err = 0;
        } else if (type == 107 && m->aux107_valid) {
            memcpy(key, m->aux107_key, 32);
            err = 0;
        }
    }
    pthread_mutex_unlock(&media_lock);
    return err;
}
static int derive_stream(cp_pair_connection *pair,struct media_stream *stream)
{
    char salt[64];
    snprintf(salt,sizeof(salt),"DataStream-Salt%llu",(unsigned long long)stream->id);
    int err=cp_pair_derive(pair,salt,"DataStream-Output-Encryption-Key",stream->read_key);
    if(!err)err=cp_pair_derive(pair,salt,"DataStream-Input-Encryption-Key",stream->write_key);
    return err;
}
int cp_media_prepare(void *owner,void *session,void *request,cp_pair_connection *pair)
{
    struct media_session pending, *m;
    void *array;
    long count,i;
    unsigned j;
    int err=0, fresh=0, buffered_seen=0;
    pthread_once(&cf_once,resolve_cf);
    if(!cf.ready || !cp_pair_is_encrypted(pair))return kStateErr;
    struct media_ticket ticket=media_capture(session,0);
    media_mutation_lock();
    m=find_session(session);
    if((ticket.session && !media_matches(ticket)) || (!ticket.session && m)) {err=kStateErr;goto exit;}
    if(!m)for(j=0;j<SESSIONS;++j)if(sessions[j].owner==owner){err=kStateErr;goto exit;}
    if(!m){for(j=0;j<SESSIONS;++j)if(!sessions[j].owner){m=&sessions[j];break;}fresh=1;}
    if(!m || m->retired){err=kStateErr;goto exit;}
    pending=*m;
    if(fresh){
        if(media_generation==UINT64_MAX){err=kStateErr;goto exit;}
        pending.generation=++media_generation;
        pending.owner=owner;pending.session=session;
        err=cp_pair_derive(pair,"Events-Salt","Events-Read-Encryption-Key",pending.event_read);
        if(!err)err=cp_pair_derive(pair,"Events-Salt","Events-Write-Encryption-Key",pending.event_write);
        if(err)goto exit;
    }
    array=stream_array(request);
    if(get(request,"streams") && !array){err=kParamErr;goto exit;}
    count=array?cf.count(array):0;
    if(count<0 || count>STREAMS+1){err=kUnsupportedErr;goto exit;}
    for(i=0;i<count;++i){
        void *desc=cf.at(array,i);
        if(!desc || cf.type(desc)!=cf.dict_type()){err=kParamErr;goto exit;}
        int type=(int)number(desc,"type",&err), slot=slot_for(type);
        if(!err && type==103){
            /* APAP carries its own authenticated SETUP shk, format index and
             * lifecycle. Delegate to the same receiver used by wired, before
             * committing any new realtime stream or mutating the request. */
            if(buffered_seen++ || !spa_buffered_wireless_validate){err=kUnsupportedErr;goto exit;}
            err=spa_buffered_wireless_validate(session,desc);
            if(err)goto exit;
            LOG_INFO(LOG_MODULE,"SETUP wireless audio stream type=103 (APAP buffered TCP)");
            continue;
        }
        if(!err && type==CP_IAP_STREAM_TYPE){
            /* DataStream type 130 (iAPChannel): validate UUID + derive output key
             * from "DataStream-Salt<seed>" just like LIVI iapTunnel.ts.
             * Foreign/unknown DataStream UUIDs are skipped cleanly (LIVI cpStack.ts:1044). */
            void *uobj=get(desc,"clientTypeUUID");
            char ubuf[64]={0};
            if(!cf.str_cstr || !uobj || !cf.str_cstr(uobj,ubuf,(long)sizeof(ubuf),0x08000100) ||
               strcasecmp(ubuf,CP_IAP_DATASTREAM_UUID)!=0){
                LOG_INFO(LOG_MODULE,"SETUP skipping non-iAPChannel DataStream 130 uuid=%s",
                         ubuf[0]?ubuf:"<missing>");
                continue;
            }
            int seed_err=0;
            uint64_t seed=(uint64_t)number(desc,"seed",&seed_err);
            if(seed_err){err=kParamErr;goto exit;}
            char salt[64];
            uint8_t iap_key[32];
            snprintf(salt,sizeof(salt),"DataStream-Salt%llu",(unsigned long long)seed);
            err=cp_pair_derive(pair,salt,"DataStream-Output-Encryption-Key",iap_key);
            if(!err)err=cp_iap_channel_stage(session,iap_key,seed);
            erase(iap_key,sizeof(iap_key));
            if(err)goto exit;
            continue;
        }
        if(!err && (type==106 || type==107)) {
            int id_err=0;
            uint64_t cid=(uint64_t)number(desc,"streamConnectionID",&id_err);
            if(!id_err && cid) {
                char salt[64];
                snprintf(salt,sizeof(salt),"DataStream-Salt%llu",(unsigned long long)cid);
                if(type==106) {
                    if(cp_pair_derive(pair,salt,"DataStream-Output-Encryption-Key",pending.aux106_key)==0)
                        pending.aux106_valid=1;
                } else {
                    if(cp_pair_derive(pair,salt,"DataStream-Input-Encryption-Key",pending.aux107_key)==0)
                        pending.aux107_valid=1;
                }
            }
            continue;
        }
        if(err || slot<0){err=kUnsupportedErr;goto exit;}
        struct media_stream *s=&pending.streams[slot];
        if(s->active){err=kStateErr;goto exit;}
        uint64_t id=(uint64_t)number(desc,"streamConnectionID",&err);
        uint64_t format=0;
        unsigned audio_latency=0;
        uint16_t remote_cport=0;
        if(err || !id){err=kParamErr;goto exit;}
        for(j=0;j<pending.used_count;++j)if(pending.used[j]==id){err=kStateErr;goto exit;}
        if(type!=110 && type!=111){
            format=(uint64_t)number(desc,"audioFormat",&err);
            uint64_t pcm16=0;
            for(j=2;j<=11;++j)pcm16|=UINT64_C(1)<<j;
            pcm16|=(UINT64_C(1)<<14)|(UINT64_C(1)<<15);
            uint64_t supported=pcm16;
            if(cp_wireless_audio_enabled()) supported|=cp_audio_codec_formats();
            /* Wireless MainHigh is AAC media on the wire. Stock210 has one
             * native main-audio context (100); alias only this admitted path,
             * never calls/PCM or buffered103. */
            if(type==102) supported&=CP_AUDIO_AAC;
            if(err || !format || (format&(format-1)) || !(format&supported)) {err=kUnsupportedErr;goto exit;}
            if(type==102) {
                /* Wireless MainHigh AAC-LC is burst-delivered (LIVI cpStack.ts:
                 * audioLatencyMs=1000). Honour phone's audioLatencyMs [250..1000]
                 * instead of stock libairplay's 50ms wired floor. */
                int lat_err=0, cp_err=0;
                int64_t req_lat=number(desc,"audioLatencyMs",&lat_err);
                int64_t req_cp=number(desc,"controlPort",&cp_err);
                if(!lat_err && req_lat>0) {
                    if(req_lat<250) req_lat=250;
                    if(req_lat>1000) req_lat=1000;
                    audio_latency=(unsigned)req_lat;
                } else {
                    audio_latency=600u;
                }
                if(!cp_err && req_cp>0 && req_cp<=65535) {
                    remote_cport=(uint16_t)req_cp;
                } else {
                    remote_cport=CP_MH_DEFAULT_REMOTE_PORT;
                }
                LOG_INFO(LOG_MODULE,"SETUP wireless audio stream type=102 (MainHigh AAC) fmt=%#llx latency=%ums remoteControlPort=%u",
                         (unsigned long long)format,audio_latency,(unsigned)remote_cport);
            }
        }
        memset(s,0,sizeof(*s));s->wire_type=type;s->type=type==102?100:type;
        s->id=id;s->active=1;s->audio_format=format;s->audio_latency_ms=audio_latency;
        s->remote_control_port=remote_cport;
        err=derive_stream(pair,s);if(err)goto exit;
        if(media_generation==UINT64_MAX){err=kStateErr;goto exit;}
        s->generation=++media_generation;
        pending.used[pending.used_next]=id;
        pending.used_next=(pending.used_next+1u)%HISTORY;
        if(pending.used_count<HISTORY)++pending.used_count;
    }
    /* Create MainHigh RTCP control engine BEFORE committing *m = pending so a
     * resource failure never leaves partial session or stream slots committed. */
    if(pending.streams[0].active && pending.streams[0].wire_type==102 && !pending.streams[0].mh_ctrl) {
        void *jitter=(uint8_t *)session+S_MAIN+32;
        pending.streams[0].mh_ctrl=cp_mainhigh_control_create(
            pending.streams[0].generation, pending.streams[0].read_key, jitter,
            cp_pair_open, cp_wireless_audio_receive);
        if(!pending.streams[0].mh_ctrl) {
            err=kNoResourcesErr;
            goto exit;
        }
        cp_mainhigh_control_set_remote_port(pending.streams[0].mh_ctrl, pending.streams[0].remote_control_port);
    }
    *m=pending;
    /* Publish only after validating the entire request and deriving all
     * keys. Native platform callbacks must see main100 as well. The response
     * restores the phone's 102; connection IDs and keys are unchanged. */
    for(i=0;i<count;++i){void *desc=cf.at(array,i);
        if(number(desc,"type",NULL)==102)set_number(desc,"type",100);
    }
exit:
    erase(&pending,sizeof(pending));
    media_mutation_unlock();
    if(err)LOG_WARN(LOG_MODULE,"SETUP crypto rejected status=%d%s",err,ap_status(err));
    return err;
}
void cp_media_setup_response(hook_setup_ctx_t *setup)
{
    struct media_session *m;
    pthread_mutex_lock(&media_lock);
    m=find_session(setup->session);
    if(m && !setup->result) {
        m->timing_fd=(int)cp210_get(setup->session,5076);
        if(m->streams[2].active) {
            /* Raise TCP SO_RCVBUF on the screen listen fd BEFORE sending
             * SETUP dataPort to iOS so SYN-ACK advertises wscale=3 and
             * accepted stream-110 sockets inherit 256 KB regardless of sysctl. */
            int listen_fd=(int)cp210_get(setup->session,S_SCREEN_LISTEN);
            if(listen_fd>2) {
                int rcvbuf=SCREEN_RCVBUF_BYTES;
                int actual=0;
                socklen_t len=sizeof(actual);
                (void)setsockopt(listen_fd,SOL_SOCKET,SO_RCVBUF,&rcvbuf,sizeof(rcvbuf));
                (void)getsockopt(listen_fd,SOL_SOCKET,SO_RCVBUF,&actual,&len);
                LOG_INFO(LOG_MODULE,"110 listen socket fd=%d rcvbuf=%d",listen_fd,actual);
            }
        }
    }
    if(m && !setup->result && setup->response){
        void *a=stream_array(setup->response);
        long i,n=a?cf.count(a):0;
        for(i=0;i<n;++i){
            void *desc=cf.at(a,i);
            int slot=slot_for((int)number(desc,"type",NULL));
            if(slot>=0 && m->streams[slot].active) {
                set_number(desc,"streamConnectionID",(int64_t)m->streams[slot].id);
                set_number(desc,"type",m->streams[slot].wire_type);
                if(m->streams[slot].wire_type==102 && m->streams[slot].mh_ctrl) {
                    uint16_t cport=cp_mainhigh_control_port(m->streams[slot].mh_ctrl);
                    if(cport)set_number(desc,"controlPort",(int64_t)cport);
                }
            }
        }
    }
    /* On failure stock performs teardown itself before returning. Keep the
     * history until the HTTP finalizer so IDs/nonces cannot be reused. */
    pthread_mutex_unlock(&media_lock);
}
void cp_media_teardown_request(void *session,void *request,int reason)
{
    (void)reason;
    int stop_screen=0;
    pthread_mutex_lock(&media_lock);
    struct media_session *m=find_session(session);
    if(m){
        if(!request){
            stop_screen=1;
        } else {
            void *array=stream_array(request);long n=array?cf.count(array):0;
            for(long i=0;i<n;++i){
                void *desc=cf.at(array,i);
                int64_t t=number(desc,"type",NULL);
                if(t==110)stop_screen=1;
                if(t==102 && cp_wireless_audio_enabled() &&
                   m->streams[0].active && m->streams[0].wire_type==102)
                    set_number(desc,"type",100);
            }
        }
    }
    pthread_mutex_unlock(&media_lock);
    if(stop_screen)(void)cp_media_shutdown_screen(session);
}
static void destroy_mh_controls(cp_mainhigh_control **list, unsigned count)
{
    for(unsigned i=0;i<count;++i) {
        struct cp_mh_stats st;
        memset(&st, 0, sizeof(st));
        cp_mainhigh_control_snapshot(list[i], NULL, &st);
        LOG_INFO(LOG_MODULE,
                 "MainHigh control stats remote_port=%u peer=%d sync=%u req=%u retry=%u resp=%u futile=%u auth_fail=%u malformed=%u",
                 (unsigned)st.remote_port, st.peer_valid, st.sync_rx,
                 st.retx_req_tx, st.retx_retry_tx, st.retx_resp_rx,
                 st.retx_futile_rx, st.retx_auth_fail, st.malformed_rx);
        cp_mainhigh_control_destroy(list[i]);
    }
}
void cp_media_teardown(void *session,void *request,int reason)
{
    unsigned i;
    cp_mainhigh_control *to_destroy[STREAMS];
    unsigned destroy_count=0;
    (void)reason;
    struct media_ticket ticket=media_capture(session,0);
    if(!ticket.session)return;
    media_mutation_lock();
    struct media_session *m=media_matches(ticket)?ticket.session:NULL;
    if(m){
        for(i=0;i<STREAMS;++i){
            int stopped=!request;
            if(request){void *a=stream_array(request);long j,n=a?cf.count(a):0;
                for(j=0;j<n;++j)if(number(cf.at(a,j),"type",NULL)==m->streams[i].type)stopped=1;}
            if(stopped && (!request || m->streams[i].generation==ticket.streams[i])) {
                if(m->streams[i].mh_ctrl)to_destroy[destroy_count++]=m->streams[i].mh_ctrl;
                erase(&m->streams[i],sizeof(m->streams[i]));
            }
        }
        if(!request){m->retired=1;erase(m->event_read,32);erase(m->event_write,32);}
    }
    media_mutation_unlock();
    destroy_mh_controls(to_destroy, destroy_count);
}
void cp_media_forget(void *owner)
{
    unsigned i;
    cp_mainhigh_control *to_destroy[STREAMS];
    unsigned destroy_count=0;
    struct media_ticket ticket=media_capture(owner,1);
    if(!ticket.session)return;
    media_mutation_lock();
    if(media_matches(ticket)) {
        for(i=0;i<STREAMS;++i)
            if(ticket.session->streams[i].mh_ctrl)
                to_destroy[destroy_count++]=ticket.session->streams[i].mh_ctrl;
        erase(ticket.session,sizeof(*ticket.session));
    }
    media_mutation_unlock();
    destroy_mh_controls(to_destroy, destroy_count);
}

/* Events share stock HTTP message machinery but have their own transport. */
HOOK_EXPORT int HTTPClientCreateWithSocket(void **out,int fd)
{
    uint8_t r[32],w[32];
    unsigned i;
    int matched=0,err;
    pthread_once(&libc_once,resolve_libc);
    if(!libc.http_client_create)return kUnsupportedErr;
    pthread_mutex_lock(&media_lock);
    for(i=0;i<SESSIONS;++i)if(sessions[i].owner && !sessions[i].retired &&
        (uint8_t *)out==(uint8_t *)sessions[i].session+S_EVENT_CLIENT){
        memcpy(r,sessions[i].event_read,32);memcpy(w,sessions[i].event_write,32);matched=1;break;
    }
    pthread_mutex_unlock(&media_lock);
    if(!matched)return libc.http_client_create(out,fd);
    pthread_mutex_lock(&event_lock);
    for(i=0;i<SESSIONS;++i)if(!events[i].used)break;
    err=i==SESSIONS?kNoResourcesErr:cp_pair_transport_create(fd,r,w,&events[i].transport);
    erase(r,32);erase(w,32);
    if(!err){
        int nodelay=1;
        (void)setsockopt(fd,IPPROTO_TCP,TCP_NODELAY,&nodelay,sizeof(nodelay));
        events[i].used=1;events[i].fd=fd;
        event_fds[i]=fd;__sync_synchronize();++event_active_count;
    }
    pthread_mutex_unlock(&event_lock);
    if(err)return err;
    err=libc.http_client_create(out,fd);
    if(err){
        pthread_mutex_lock(&event_lock);
        if(events[i].used && events[i].fd==fd){
            cp_pair_connection_free(events[i].transport);memset(&events[i],0,sizeof(events[i]));
            event_fds[i]=-1;__sync_synchronize();if(event_active_count)--event_active_count;
        }
        pthread_mutex_unlock(&event_lock);
    }
    return err;
}
int cp_media_event_read(int fd,void *message,int *result)
{
    unsigned i;int handled=0;
    pthread_mutex_lock(&event_lock);
    for(i=0;i<SESSIONS;++i)if(events[i].used && events[i].fd==fd){
        *result=cp210_read_message(events[i].transport,message);handled=1;break;
    }
    pthread_mutex_unlock(&event_lock);return handled;
}
int cp_media_event_write(int fd,struct iovec **vectors,int *count,int *result)
{
    unsigned i;int handled=0;
    pthread_mutex_lock(&event_lock);
    for(i=0;i<SESSIONS;++i)if(events[i].used && events[i].fd==fd){
        *result=cp_pair_writev(events[i].transport,vectors,count);handled=1;break;
    }
    pthread_mutex_unlock(&event_lock);return handled;
}
/* HTTPClientInvalidate is asynchronous. Only the actual close relinquishes
 * the fd. Keep crypto attached until then, under the same lock as I/O, but
 * skip event_lock completely on the 99.99% of fds that are not event sockets. */
HOOK_EXPORT int close(int fd)
{
    pthread_once(&libc_once,resolve_libc);
    if(!libc.close_fn){errno=ENOSYS;return -1;}
    if(fd>=0 && event_active_count){
        unsigned i;int maybe_event=0;
        __sync_synchronize();
        for(i=0;i<SESSIONS;++i)if(event_fds[i]==fd){maybe_event=1;break;}
        if(maybe_event){
            int result,saved;
            pthread_mutex_lock(&event_lock);
            result=libc.close_fn(fd);saved=errno;
            for(i=0;i<SESSIONS;++i)if((result==0 || saved==EBADF) && events[i].used && events[i].fd==fd){
                cp_pair_connection_free(events[i].transport);memset(&events[i],0,sizeof(events[i]));
                event_fds[i]=-1;__sync_synchronize();if(event_active_count)--event_active_count;
                break;
            }
            pthread_mutex_unlock(&event_lock);errno=saved;return result;
        }
    }
    return libc.close_fn(fd);
}

/* A wrapper for this one NetSocket instance preserves stock timing, command
 * processing, decoder selection, and render callbacks. No TCP proxy/thread. */
typedef int (*net_read_fn)(void *,size_t,size_t,void *,size_t *,int,int);
struct screen_reader {
    void *session;
    void *net;net_read_fn real;
    int sock_fd;
    uint8_t key[32],aad[128];uint64_t nonce;
    size_t body;int encrypted;
    uint64_t win_start_ns, last_frame_ns;
    uint64_t read_ns_sum, read_ns_max, aead_ns_sum, aead_ns_max, win_bytes;
    uint32_t win_frames, gap_ms_max;
};
static uint64_t screen_now_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}
static struct screen_reader *readers[SESSIONS];
/* The native ProcessFrames invocation owns each stack reader and calls its
 * NetSocket reader synchronously until it returns. This mutex only protects
 * registry publication/lookup, never network I/O or AEAD. In particular, the
 * per-read lookup must not wait behind media_lock's audio decode/encode/send.
 * Registration/removal lock order is media_lock -> screen_readers_lock. */
static pthread_mutex_t screen_readers_lock = PTHREAD_MUTEX_INITIALIZER;
static struct media_session *screen_session(void *screen)
{
    unsigned i;
    for(i=0;i<SESSIONS;++i)if(sessions[i].owner && sessions[i].streams[2].active &&
        cp210_ptr(sessions[i].session,S_SCREEN)==screen)return &sessions[i];
    return NULL;
}
static struct media_stream *screen_stream(void *screen)
{
    struct media_session *s=screen_session(screen);
    return s?&s->streams[2]:NULL;
}
int cp_media_shutdown_screen(void *session)
{
    int shut_fds[SESSIONS];
    unsigned i, count=0;
    if(!session)return 0;
    pthread_mutex_lock(&screen_readers_lock);
    for(i=0;i<SESSIONS;++i) {
        struct screen_reader *r=readers[i];
        if(r && r->session==session && r->sock_fd>2) {
            int fd=r->sock_fd;
            r->sock_fd=-1;
            /* Non-blocking kernel wakeup while screen_readers_lock pins r/fd
             * before ProcessFrames unregisters and stock closes/reuses fd.
             * Avoids a 30s AirPlayReceiverSessionScreen kTimeoutErr stall and
             * SI TIMEOUT_SHUTDOWN core dump when a wireless phone vanishes. */
            (void)shutdown(fd,SHUT_RDWR);
            shut_fds[count++]=fd;
        }
    }
    pthread_mutex_unlock(&screen_readers_lock);
    for(i=0;i<count;++i) {
        (void)shut_fds[i];
        LOG_WARN(LOG_MODULE,"shut down wireless screen 110 socket fd=%d",shut_fds[i]);
    }
    return (int)count;
}
static int screen_read(void *net,size_t min,size_t max,void *buffer,size_t *length,int flags,int timeout)
{
    unsigned i;struct screen_reader *r=NULL;int err;size_t got=0;
    pthread_mutex_lock(&screen_readers_lock);
    for(i=0;i<SESSIONS;++i)if(readers[i] && readers[i]->net==net){r=readers[i];break;}
    pthread_mutex_unlock(&screen_readers_lock);
    if(length)*length=0;
    if(!r || min!=max)return kStateErr;
    if(!r->body){
        if(max!=sizeof(r->aad))return kStateErr;
        err=r->real(net,min,max,buffer,&got,flags,timeout);if(err)return err;
        if(got!=max)return kStateErr;
        memcpy(r->aad,buffer,sizeof(r->aad));
        r->body=cp210_get(buffer,0);r->encrypted=r->aad[4]==0;
        if(r->body>FRAME_LIMIT || (r->encrypted && r->body<=16))return kParamErr;
        if(r->encrypted){r->body-=16;cp210_set(buffer,0,(uint32_t)r->body);}
        if(length)*length=max;
        return 0;
    }
    if(max!=r->body)return kStateErr;
    uint64_t t0=screen_now_ns();
    err=r->real(net,min,max,buffer,&got,flags,timeout);if(err)return err;
    if(got!=max)return kStateErr;
    uint64_t t_aead0=0, t_aead1=0;
    if(r->encrypted){
        uint8_t tag[16],nonce[8];
        if(r->nonce==UINT64_MAX)return kStateErr;
        err=r->real(net,16,16,tag,&got,flags,timeout);if(err)return err;
        if(got!=16)return kStateErr;
        t_aead0=screen_now_ns();
        nonce_bytes(r->nonce,nonce);
        err=cp_pair_open(r->key,nonce,r->aad,128,buffer,max,tag,buffer);
        t_aead1=screen_now_ns();
        if(err){LOG_WARN(LOG_MODULE,"screen authentication rejected");return kAuthenticationErr;}
        ++r->nonce;
    }
    uint64_t t1=t_aead1?t_aead1:screen_now_ns();
    uint64_t read_ns=(t_aead0 && t_aead0>=t0)?(t_aead0-t0):(t1>=t0?(t1-t0):0);
    uint64_t aead_ns=(t_aead1>=t_aead0)?(t_aead1-t_aead0):0;
    if(!r->win_start_ns)r->win_start_ns=t1;
    if(r->last_frame_ns && t1>r->last_frame_ns){
        uint32_t gap_ms=(uint32_t)((t1-r->last_frame_ns)/UINT64_C(1000000));
        if(gap_ms>r->gap_ms_max)r->gap_ms_max=gap_ms;
    }
    r->last_frame_ns=t1;
    r->win_frames++;
    r->win_bytes+=(uint64_t)max+(r->encrypted?144u:128u);
    r->read_ns_sum+=read_ns;
    if(read_ns>r->read_ns_max)r->read_ns_max=read_ns;
    r->aead_ns_sum+=aead_ns;
    if(aead_ns>r->aead_ns_max)r->aead_ns_max=aead_ns;
    uint64_t win_ns=t1>=r->win_start_ns?(t1-r->win_start_ns):0;
    if(win_ns>=UINT64_C(2000000000) && r->win_frames){
        uint64_t win_ms=win_ns/UINT64_C(1000000);
        unsigned fps_x10=(unsigned)((uint64_t)r->win_frames*10000u/win_ms);
        unsigned long long kbps=(unsigned long long)(r->win_bytes*8u/win_ms);
        unsigned long long r_avg=(unsigned long long)(r->read_ns_sum/r->win_frames/1000u);
        unsigned long long r_max=(unsigned long long)(r->read_ns_max/1000u);
        unsigned long long a_avg=(unsigned long long)(r->aead_ns_sum/r->win_frames/1000u);
        unsigned long long a_max=(unsigned long long)(r->aead_ns_max/1000u);
        LOG_INFO(LOG_MODULE,"110 stats: fps=%u.%u kbps=%llu frames=%u bytes=%llu read_avg_us=%llu read_max_us=%llu aead_avg_us=%llu aead_max_us=%llu gap_max_ms=%u",
                 fps_x10/10u,fps_x10%10u,kbps,r->win_frames,(unsigned long long)r->win_bytes,
                 r_avg,r_max,a_avg,a_max,r->gap_ms_max);
        r->win_start_ns=t1;
        r->win_frames=0;r->win_bytes=0;
        r->read_ns_sum=0;r->read_ns_max=0;
        r->aead_ns_sum=0;r->aead_ns_max=0;
        r->gap_ms_max=0;
    }
    r->body=0;
    if(length)*length=max;
    return 0;
}
HOOK_EXPORT int AirPlayReceiverSessionScreen_SetSecurityInfo(void *screen,const void *key_bytes,const void *iv)
{
    int matched;
    pthread_once(&libc_once,resolve_libc);
    pthread_mutex_lock(&media_lock);matched=screen_stream(screen)!=NULL;pthread_mutex_unlock(&media_lock);
    if(!matched)return libc.screen_set_sec?libc.screen_set_sec(screen,key_bytes,iv):kUnsupportedErr;
    /* A fresh stock screen object must have no previously initialized AES. */
    return ((uint8_t *)screen)[SCREEN_AES_VALID]?kStateErr:0;
}
HOOK_EXPORT int AirPlayReceiverSessionScreen_ProcessFrames(void *screen,void *net,int timeout)
{
    struct screen_reader r;unsigned i;int result;
    pthread_once(&libc_once,resolve_libc);
    if(!libc.screen_process)return kUnsupportedErr;
    memset(&r,0,sizeof(r));
    pthread_mutex_lock(&media_lock);
    struct media_session *owner=screen_session(screen);
    struct media_stream *stream=owner?&owner->streams[2]:NULL;
    if(!stream){pthread_mutex_unlock(&media_lock);return libc.screen_process(screen,net,timeout);}
    if(stream->failed){pthread_mutex_unlock(&media_lock);return kAuthenticationErr;}
    int sock_fd=(net && cp210_get(net,NET_MAGIC)==NET_MAGIC_VALUE)?(int)cp210_get(net,NET_FD):-1;
    pthread_mutex_lock(&screen_readers_lock);
    for(i=0;i<SESSIONS;++i)if(!readers[i])break;
    if(i==SESSIONS){
        pthread_mutex_unlock(&screen_readers_lock);
        pthread_mutex_unlock(&media_lock);return kStateErr;
    }
    r.session=owner->session;
    r.net=net;r.real=(net_read_fn)cp210_ptr(net,NET_READ);
    r.sock_fd=sock_fd>2?sock_fd:-1;
    memcpy(r.key,stream->read_key,32);r.nonce=stream->receive_nonce;
    readers[i]=&r;cp210_set(net,NET_READ,(uint32_t)(uintptr_t)screen_read);
    pthread_mutex_unlock(&screen_readers_lock);
    pthread_mutex_unlock(&media_lock);
    if(sock_fd>2) {
        int cur_rcvbuf=0;
        socklen_t len=sizeof(cur_rcvbuf);
        if(getsockopt(sock_fd,SOL_SOCKET,SO_RCVBUF,&cur_rcvbuf,&len)==0 &&
           cur_rcvbuf<SCREEN_RCVBUF_BYTES) {
            int want_rcvbuf=SCREEN_RCVBUF_BYTES;
            (void)setsockopt(sock_fd,SOL_SOCKET,SO_RCVBUF,&want_rcvbuf,sizeof(want_rcvbuf));
            len=sizeof(cur_rcvbuf);
            (void)getsockopt(sock_fd,SOL_SOCKET,SO_RCVBUF,&cur_rcvbuf,&len);
        }
        LOG_INFO(LOG_MODULE,"110 screen socket fd=%d rcvbuf=%d",sock_fd,cur_rcvbuf);
    }
    result=libc.screen_process(screen,net,timeout);
    pthread_mutex_lock(&media_lock);
    pthread_mutex_lock(&screen_readers_lock);
    cp210_set(net,NET_READ,(uint32_t)(uintptr_t)r.real);readers[i]=NULL;
    pthread_mutex_unlock(&screen_readers_lock);
    stream->receive_nonce=r.nonce;stream->failed=1; /* No resumed TCP stream with reused nonce. */
    pthread_mutex_unlock(&media_lock);
    erase(&r,sizeof(r));return result;
}

/* Audio socket wrappers touch only descriptors owned by registered streams. */
static struct media_stream *audio_stream(int fd,void **context)
{
    unsigned i,j;
    if(fd<=2)return NULL;
    for(i=0;i<SESSIONS;++i)if(sessions[i].owner)for(j=0;j<2;++j){
        void *ctx=(uint8_t *)sessions[i].session+(j?S_ALT:S_MAIN);
        if(sessions[i].streams[j].active && (int)cp210_get(ctx,16)==fd){
            if(context)*context=ctx;
            return &sessions[i].streams[j];
        }
    }
    return NULL;
}
struct audio_ticket {
    struct media_stream *stream;
    void *context;
    uint64_t generation;
    int need_peer;
};
/* Snapshot BEFORE a blocking receive or waiting for a direction gate. Never
 * attribute a delayed old packet/caller to a replacement using the same fd. */
static struct audio_ticket audio_capture(int fd)
{
    struct audio_ticket t={0};
    pthread_mutex_lock(&media_lock);
    t.stream=audio_stream(fd,&t.context);
    if(t.stream){
        t.generation=t.stream->generation;
        t.need_peer=(t.stream->wire_type==102 && t.stream->mh_ctrl && !t.stream->peer_learned);
    }
    pthread_mutex_unlock(&media_lock);
    return t;
}
static int audio_begin(const struct audio_ticket *t,pthread_mutex_t *direction)
{
    int valid;
    pthread_mutex_lock(direction);
    pthread_mutex_lock(&media_lock);
    valid=t->stream->active && t->stream->generation==t->generation;
    pthread_mutex_unlock(&media_lock);
    if(!valid)pthread_mutex_unlock(direction);
    return valid;
}
HOOK_EXPORT int SocketRecvFrom(int fd,void *buffer,size_t capacity,size_t *length,void *from,
                               size_t from_max,size_t *from_len,uint64_t *ticks,uint32_t *ifindex,char *ifname)
{
    int err;uint8_t *packet=buffer;
    struct sockaddr_storage local_from;
    size_t local_from_len=0;
    void *use_from=from;
    size_t use_from_max=from_max;
    size_t *use_from_len=from_len;
    pthread_once(&libc_once,resolve_libc);
    if(!libc.socket_recv_from)return kUnsupportedErr;
    struct audio_ticket ticket=audio_capture(fd);
    if(ticket.need_peer && !use_from) {
        memset(&local_from,0,sizeof(local_from));
        use_from=&local_from;
        use_from_max=sizeof(local_from);
        use_from_len=&local_from_len;
    }
    err=libc.socket_recv_from(fd,buffer,capacity,length,use_from,use_from_max,use_from_len,ticks,ifindex,ifname);
    if(err){
        /* Stock TimingThread ignores hard recv errors (e.g. ICMP ECONNREFUSED)
         * and spins at priority19. Never stall normal non-blocking EAGAIN/EWOULDBLOCK
         * or timeout polls (which would skew NTP sync by >100 ms). */
        int owned=0;
        if(fd>2 && err!=EINTR && err!=EAGAIN && err!=EWOULDBLOCK && err!=ETIMEDOUT &&
           err!=-6722 && err!=-6740) {
            pthread_mutex_lock(&media_lock);
            for(unsigned i=0;i<SESSIONS;++i)
                if(sessions[i].owner && !sessions[i].retired && sessions[i].timing_fd==fd){owned=1;break;}
            pthread_mutex_unlock(&media_lock);
        }
        if(owned){int saved_errno=errno;usleep(100000);errno=saved_errno;}
        return err;
    }
    if(ticket.stream){
        if(!audio_begin(&ticket,&media_rx_lock)){
            if(length)*length=0;
            return kStateErr;
        }
        void *ctx=ticket.context;
        struct media_stream *s=ticket.stream;
        size_t n=length?*length:0;
        unsigned frame_bytes=cp210_get(ctx,1600);
        int compressed=(s->audio_format&(CP_AUDIO_AAC|CP_AUDIO_OPUS))!=0;
        if(n<=36 || n>capacity || packet[0]!=0x80 || !frame_bytes ||
            (!compressed && (n-36)%frame_bytes))err=kParamErr;
        else {
            /* Modern iOS (OS build >13A1): timestamp+SSRC are the AAD. */
            err=cp_pair_open(s->read_key,packet+n-8,packet+4,8,packet+12,n-36,packet+n-24,packet+12);
            if(!err && compressed) {
                uint32_t stamp=((uint32_t)packet[4]<<24)|((uint32_t)packet[5]<<16)|
                               ((uint32_t)packet[6]<<8)|packet[7];
                err=cp_wireless_audio_receive((uint8_t *)ctx+32,stamp,packet+12,n-36);
                if(!err && s->wire_type==102 && s->mh_ctrl) {
                    if(!s->rcvbuf_tuned && fd>2) {
                        int rcvbuf=262144;
                        (void)setsockopt(fd,SOL_SOCKET,SO_RCVBUF,&rcvbuf,sizeof(rcvbuf));
                        s->rcvbuf_tuned=1;
                    }
                    if(!s->peer_learned) {
                        size_t addr_len=use_from_len?*use_from_len:0;
                        int ok=0;
                        if(use_from && addr_len>=sizeof(struct sockaddr)) {
                            ok=cp_mainhigh_control_set_peer_addr(s->mh_ctrl,use_from,addr_len);
                        }
                        if(!ok && fd>2) {
                            struct sockaddr_storage peer_sa;
                            socklen_t peer_sl=sizeof(peer_sa);
                            if(getpeername(fd,(struct sockaddr *)&peer_sa,&peer_sl)==0 &&
                               peer_sl>=sizeof(struct sockaddr)) {
                                ok=cp_mainhigh_control_set_peer_addr(s->mh_ctrl,&peer_sa,(size_t)peer_sl);
                            }
                        }
                        if(ok)s->peer_learned=1;
                    }
                    struct timespec ts;
                    uint64_t now_ns=clock_gettime(CLOCK_MONOTONIC,&ts)==0
                        ?(uint64_t)ts.tv_sec*UINT64_C(1000000000)+(uint64_t)ts.tv_nsec:0;
                    uint16_t seq=(uint16_t)(((uint16_t)packet[2]<<8)|packet[3]);
                    cp_mainhigh_control_on_rtp_seq(s->mh_ctrl,seq,now_ns);
                }
            }
            if(!err)*length=n-24;
        }
        if(err && length)*length=0;
        pthread_mutex_unlock(&media_rx_lock);
    }
    return err;
}
struct audio_send {
    ssize_t (*send)(int,const void *,size_t,int,const struct sockaddr *,socklen_t);
    struct media_stream *stream;
    const uint8_t *header;
    int fd,flags;
    const struct sockaddr *to;
    socklen_t to_len;
};
static int send_compressed(void *context,const uint8_t *au,size_t length,uint32_t timestamp)
{
    struct audio_send *c=context;
    struct media_stream *s=c->stream;
    uint8_t packet[1452],nonce[8];
    if(!length || length>CP_AUDIO_AU_MAX || s->send_nonce==UINT64_MAX) { errno=EOVERFLOW;return -1; }
    memcpy(packet,c->header,12);
    packet[2]=(uint8_t)(s->send_sequence>>8);packet[3]=(uint8_t)s->send_sequence++;
    packet[4]=(uint8_t)(timestamp>>24);packet[5]=(uint8_t)(timestamp>>16);
    packet[6]=(uint8_t)(timestamp>>8);packet[7]=(uint8_t)timestamp;
    nonce_bytes(s->send_nonce++,nonce);
    cp_pair_seal(s->write_key,nonce,packet+4,8,au,length,packet+12,packet+12+length);
    memcpy(packet+12+length+16,nonce,8);
    ssize_t n=c->send(c->fd,packet,12+length+24,c->flags,c->to,c->to_len);
    erase(packet,sizeof(packet));
    if(n!=(ssize_t)(12+length+24)) { if(n>=0)errno=EIO;return -1; }
    return 0;
}
HOOK_EXPORT ssize_t sendto(int fd,const void *buffer,size_t length,int flags,const struct sockaddr *to,socklen_t to_len)
{
    ssize_t result;size_t offset=0;
    uint8_t packet[1452],nonce[8];const uint8_t *source=buffer;
    pthread_once(&libc_once,resolve_libc);
    if(!libc.sendto_fn){errno=ENOSYS;return -1;}
    struct audio_ticket ticket=audio_capture(fd);
    if(!ticket.stream)return libc.sendto_fn(fd,buffer,length,flags,to,to_len);
    if(!audio_begin(&ticket,&media_tx_lock)){errno=ECANCELED;return -1;}
    void *ctx=ticket.context;
    struct media_stream *s=ticket.stream;
    unsigned frame_bytes=cp210_get(ctx,1600);
    if(length<12 || length>1452 || source[0]!=0x80 || !frame_bytes || frame_bytes>8 ||
        (length-12)%frame_bytes){errno=EINVAL;result=-1;goto exit;}
    if(!s->sequence_set){s->send_sequence=(uint16_t)((source[2]<<8)|source[3]);s->sequence_set=1;}
    uint32_t timestamp=((uint32_t)source[4]<<24)|((uint32_t)source[5]<<16)|((uint32_t)source[6]<<8)|source[7];
    if(s->audio_format&(CP_AUDIO_AAC|CP_AUDIO_OPUS)) {
        struct audio_send context={libc.sendto_fn,s,source,fd,flags,to,to_len};
        int err=cp_wireless_audio_encode((uint8_t *)ctx+32,timestamp,source+12,length-12,
                                         send_compressed,&context);
        result=err?-1:(ssize_t)length;
        if(err)errno=EIO;
        goto exit;
    }
    while(offset<length-12){
        size_t n=length-12-offset, limit=1416/frame_bytes*frame_bytes;
        if(n>limit)n=limit;
        if(s->send_nonce==UINT64_MAX){errno=EOVERFLOW;result=-1;goto exit;}
        memcpy(packet,source,12);
        packet[2]=(uint8_t)(s->send_sequence>>8);packet[3]=(uint8_t)s->send_sequence++;
        uint32_t stamp=timestamp+(uint32_t)(offset/frame_bytes);
        packet[4]=(uint8_t)(stamp>>24);packet[5]=(uint8_t)(stamp>>16);packet[6]=(uint8_t)(stamp>>8);packet[7]=(uint8_t)stamp;
        nonce_bytes(s->send_nonce++,nonce);
        cp_pair_seal(s->write_key,nonce,packet+4,8,source+12+offset,n,packet+12,packet+12+n);
        memcpy(packet+12+n+16,nonce,8);
        result=libc.sendto_fn(fd,packet,12+n+24,flags,to,to_len);
        if(result!=(ssize_t)(12+n+24)){if(result>=0)errno=EIO;result=-1;goto exit;}
        offset+=n;
    }
    result=(ssize_t)length;
exit:
    erase(packet,sizeof(packet));pthread_mutex_unlock(&media_tx_lock);return result;
}
