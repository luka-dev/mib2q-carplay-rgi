/* stock210 PCM worker boundary. Only authenticated compressed wireless streams
 * use this AU queue. Native AudioStream/QSA, focus and clock callbacks remain
 * in libairplay; ordinary wired/PCM jitter operations fall through unchanged. */
#include "audio_stream.h"
#include "audio_queue.h"
#include "media.h"
#include "stock210_abi.h"
#include "../audio/buffered_wireless.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

DEFINE_LOG_MODULE(WAUDIO);
#define AUDIO_STREAMS 16u
struct stream {
    void *jitter;
    cp_audio_queue *queue;
    cp_audio_codec *encoder;
    uint64_t format;
    unsigned eff_latency;
    uint64_t instance_id;
    uint64_t generation;
    cp_audio_geometry geometry;
    unsigned input_frames;
    uint32_t input_timestamp;
    int16_t input_pcm[960];
#if ENABLE_LOGGING
    uint32_t aus, au_bytes;     /* what the phone sent: gives the real bitrate */
    uint8_t toc;                /* first Opus TOC byte: codec mode, bandwidth, frame size */
    uint8_t *trace;             /* Siri packets, verbose diagnostics only */
    size_t trace_bytes;
#endif
};
static struct stream streams[AUDIO_STREAMS];
static struct {
    int (*init)(void *,int,int,int);
    void (*put_free)(void *,void *);
    int (*put_busy)(void *,void *);
    int (*read)(void *,void *,size_t);
    void (*free)(void *);
    /* Stock 210 libairplay.so @ 0x2c844 takes 1 arg (ctx) and returns void
     * (SDK 280/410.8 AirPlayUtils.h:208 adds a second Float64 inDelta arg). */
    void (*reset)(void *);
    uint32_t (*to_asbd)(uint64_t,uint32_t *,uint32_t *);
} real_jb;
static pthread_once_t jb_once=PTHREAD_ONCE_INIT;
static void resolve_jb(void)
{
    HOOK_LOAD_SYM(real_jb.init,RTLD_NEXT,"RTPJitterBufferInit");
    HOOK_LOAD_SYM(real_jb.put_free,RTLD_NEXT,"RTPJitterBufferPutFreeNode");
    HOOK_LOAD_SYM(real_jb.put_busy,RTLD_NEXT,"RTPJitterBufferPutBusyNode");
    HOOK_LOAD_SYM(real_jb.read,RTLD_NEXT,"RTPJitterBufferRead");
    HOOK_LOAD_SYM(real_jb.free,RTLD_NEXT,"RTPJitterBufferFree");
    HOOK_LOAD_SYM(real_jb.reset,RTLD_NEXT,"RTPJitterBufferReset");
    HOOK_LOAD_SYM(real_jb.to_asbd,RTLD_NEXT,"AirPlayAudioFormatToASBD");
}
/* Registry only. RX owns queue/decoder, TX owns encoder/PCM accumulation.
 * Init/free/reset take TX -> RX before changing either side. Media direction
 * gates precede these gates; never call media lifecycle from an emit callback. */
static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t tx_lock=PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t rx_lock=PTHREAD_MUTEX_INITIALIZER;
#if ENABLE_LOGGING
/* With the verbose marker present, keep the Opus packets of Siri's own voice so
 * the sound can be judged off the car. Never calls, never the microphone.
 * File: repeated {u32 rtp, u32 arrival_ms, u32 length, payload}, little endian. */
#define SIRI_TRACE_MAX (256u*1024u) /* ~40 s at 48 kbps */
#define SIRI_TRACE_FILES 4u
#ifndef SIRI_TRACE_PATH
#define SIRI_TRACE_PATH "/tmp/carplay_siri_%u.bin"
#endif
static unsigned siri_trace_next;
static void trace_au(struct stream *s,uint32_t timestamp,const void *au,size_t length,uint64_t now)
{
    uint32_t head[3]={timestamp,(uint32_t)(now/1000000u),(uint32_t)length};
    if(!s->aus && length && s->geometry.opus)s->toc=*(const uint8_t *)au;
    ++s->aus;s->au_bytes+=(uint32_t)length;
    if(!s->trace || length>SIRI_TRACE_MAX-sizeof(head) ||
       s->trace_bytes>SIRI_TRACE_MAX-sizeof(head)-length)return;
    memcpy(s->trace+s->trace_bytes,head,sizeof(head));
    memcpy(s->trace+s->trace_bytes+sizeof(head),au,length);
    s->trace_bytes+=sizeof(head)+length;
}
static void trace_save(uint8_t *trace,size_t bytes)
{
    char path[64];
    FILE *f;
    if(!trace)return;
    if(bytes) {
        unsigned n=__atomic_fetch_add(&siri_trace_next,1u,__ATOMIC_RELAXED)%SIRI_TRACE_FILES;
        snprintf(path,sizeof(path),SIRI_TRACE_PATH,n);
        f=fopen(path,"wb");
        if(f) {
            size_t written=fwrite(trace,1,bytes,f);
            if(fclose(f) || written!=bytes)LOG_WARN(LOG_MODULE,"siri trace incomplete: %s",path);
            else LOG_INFO(LOG_MODULE,"siri trace saved: %s bytes=%u",path,(unsigned)bytes);
        }
    }
    free(trace);
}
#endif
static uint64_t stream_generation;
static void stream_mutation_lock(void)
{ pthread_mutex_lock(&tx_lock);pthread_mutex_lock(&rx_lock); }
static void stream_mutation_unlock(void)
{ pthread_mutex_unlock(&rx_lock);pthread_mutex_unlock(&tx_lock); }
static uint64_t now_ns(void)
{ struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return (uint64_t)t.tv_sec*1000000000u+t.tv_nsec; }
int cp_wireless_audio_enabled(void)
{
    return cp_media_enabled() && cp_wireless_feature_enabled("CP_WIRELESS_AUDIO");
}
int cp_wireless_audio_asbd(uint64_t format,uint32_t *asbd,uint32_t *bits)
{
    cp_audio_geometry g;
    if (!cp_wireless_audio_enabled() || cp_audio_geometry_for(format,&g)) return 0;
    if (!asbd) return 0;
    memset(asbd,0,9*sizeof(*asbd));
    asbd[0]=g.rate; asbd[1]=UINT32_C(0x6c70636d); asbd[2]=12;
    asbd[3]=asbd[5]=g.channels*2; asbd[4]=1; asbd[6]=g.channels; asbd[7]=16;
    if (bits) *bits=16;
    return 1;
}
static struct stream *find(void *jitter)
{ unsigned i; if(!jitter)return NULL;for(i=0;i<AUDIO_STREAMS;++i) if(streams[i].jitter==jitter) return &streams[i]; return NULL; }
struct stream_ticket { struct stream *stream; uint64_t instance_id, generation; };
static struct stream_ticket stream_capture(void *jitter)
{
    struct stream_ticket t={0};
    pthread_mutex_lock(&lock);
    t.stream=find(jitter);
    if(t.stream){t.instance_id=t.stream->instance_id;t.generation=t.stream->generation;}
    pthread_mutex_unlock(&lock);
    return t;
}
static struct stream *stream_begin(struct stream_ticket t,pthread_mutex_t *direction)
{
    int valid;
    if(!t.stream)return NULL;
    pthread_mutex_lock(direction);
    pthread_mutex_lock(&lock);
    valid=t.stream->jitter && t.stream->generation==t.generation;
    pthread_mutex_unlock(&lock);
    if(!valid){pthread_mutex_unlock(direction);return NULL;}
    return t.stream;
}
/* Caller holds both direction gates and the registry lock. A delayed native
 * free/reset must not operate on a replacement at the same jitter address, but
 * an in-place RTPJitterBufferReset on the same instance must never cause a
 * concurrent RTPJitterBufferFree to skip teardown and wedge the slot. */
static int stream_mutation_matches(void *jitter,struct stream_ticket t)
{
    struct stream *current=find(jitter);
    return t.stream ? current==t.stream && current->instance_id==t.instance_id : !current;
}
/* Keep stock/negotiated wireless main-audio jitter buffer (1000 ms from
 * audioLatencyMs) by default: a 320 ms cap starved 2.4 GHz burst/Spotify
 * streams into zero-cushion stuttering. AUDIO_RT_BUFFER_MS=160..1200 can still
 * clamp it explicitly for tuning (applied after MainHigh platform-latency
 * subtraction, and values below 250 ms explicitly override the 250 ms floor);
 * 0 or unset leaves it uncapped, while telephony (80 ms) stays untouched. */
static unsigned wireless_rt_buffer_cap_ms(void)
{
    const char *v=getenv("AUDIO_RT_BUFFER_MS");
    char *end=NULL;
    unsigned long n;
    if(!v || !*v)return 0u;
    n=strtoul(v,&end,0);
    if(end==v || *end)return 0u;
    if(n==0u)return 0u;
    if(n<160u)return 160u;
    if(n>CP_AUDIO_QUEUE_MAX_LATENCY_MS)return CP_AUDIO_QUEUE_MAX_LATENCY_MS;
    return (unsigned)n;
}
HOOK_EXPORT int RTPJitterBufferInit(void *jitter,int rate,int bpf,int latency)
{
    pthread_once(&jb_once,resolve_jb);
    struct cp_media_audio_info info;
    cp_media_audio_lookup(jitter,&info);
    uint64_t format=info.format;
    unsigned media_latency=info.latency_ms;
    unsigned eff_latency=latency<0?0u:(unsigned)latency;
    int is_alt=info.is_alt;
    int is_main_high=info.is_main_high;
    unsigned rt_cap=wireless_rt_buffer_cap_ms();
    unsigned plat_ms=0u;
    int native_latency=latency;
    cp_audio_geometry geometry;
    int is_compressed=cp_audio_geometry_for(format,&geometry)==0;
    if(media_latency>eff_latency)eff_latency=media_latency;
    /* 2.4 GHz Wi-Fi RTT jitter can reach 80-120 ms; raise non-zero wireless
     * AltAudio (slot 101, e.g. 80 ms) floor to 160 ms so brief spikes never
     * drop AUs, without adding 80 ms latency to bidirectional telephony (100).
     * Siri shares slot 100 with calls but takes turns, so it gets the same
     * floor: at 80 ms every such spike punched a hole into its voice. */
    if(eff_latency>0u && eff_latency<160u && (is_alt || info.is_speech))eff_latency=160u;
    /* Arrival-relative pre-roll reduction for MainHigh (type 102), analogous to
     * SDK 280 minLatency - platformAudioLatency (without NTP/PTP clock sync):
     * subtract configured downstream QSA/CSD (+ SCENE) latency so the jitter
     * hold does not stack on top of it, floored at CP_AUDIO_QUEUE_BUFFERED_MIN_MS
     * (250 ms) unless AUDIO_RT_BUFFER_MS explicitly caps lower below.
     * Query whenever MainHigh is active so plat=%u stays accurate even at the
     * 250 ms floor; AUDIO_REPORT_EXTRA_LATENCY_ONLY=1 returns 0 (rollback). */
    if(is_main_high && cp_media_enabled() && rate>0 &&
       spa_audio_realtime_output_latency_ms) {
        unsigned ch=is_compressed?geometry.channels:(bpf>0?(unsigned)(bpf/2):0u);
        plat_ms=spa_audio_realtime_output_latency_ms((unsigned)rate,ch);
        if(plat_ms>0u && eff_latency>CP_AUDIO_QUEUE_BUFFERED_MIN_MS) {
            if(eff_latency-CP_AUDIO_QUEUE_BUFFERED_MIN_MS>plat_ms) eff_latency-=plat_ms;
            else eff_latency=CP_AUDIO_QUEUE_BUFFERED_MIN_MS;
        }
    }
    if(rt_cap>0u && !is_alt && cp_media_enabled() &&
       (format || media_latency || latency>=500)) {
        if(eff_latency>rt_cap)eff_latency=rt_cap;
        if(native_latency>(int)rt_cap)native_latency=(int)rt_cap;
    }
    if(is_compressed && eff_latency>CP_AUDIO_QUEUE_MAX_LATENCY_MS)
        eff_latency=CP_AUDIO_QUEUE_MAX_LATENCY_MS;
    /* Create codec/queue outside tx_lock/rx_lock so starting AltAudio (101)
     * never stalls an active MainHigh (102) real-time QSA read or UDP RX. */
    cp_audio_queue *new_q=NULL;
    if(is_compressed && rate==(int)geometry.rate && bpf==(int)(geometry.channels*2)) {
        new_q=cp_audio_queue_create(format,eff_latency);
    }
    struct stream *s=NULL;
    unsigned i;
    int err;
#if ENABLE_LOGGING
    uint8_t *new_trace=new_q && info.is_speech && log_verbose()?malloc(SIRI_TRACE_MAX):NULL;
#endif
    stream_mutation_lock();
    pthread_mutex_lock(&lock);
    int duplicate=find(jitter)!=NULL;
    pthread_mutex_unlock(&lock);
    if(duplicate){
        stream_mutation_unlock();
        if(new_q)cp_audio_queue_destroy(new_q);
#if ENABLE_LOGGING
        free(new_trace);
#endif
        return kStateErr;
    }
    err=real_jb.init?real_jb.init(jitter,rate,bpf,native_latency):kUnsupportedErr;
    if(err || !is_compressed) {
        stream_mutation_unlock();
        if(new_q)cp_audio_queue_destroy(new_q);
#if ENABLE_LOGGING
        free(new_trace);
#endif
        if(!err && native_latency!=latency) {
            LOG_INFO(LOG_MODULE,"pcm stream rate=%d bpf=%d latency=%d eff=%d status=%d",
                     rate,bpf,latency,native_latency,err);
        }
        return err;
    }
    pthread_mutex_lock(&lock);
    for(i=0;i<AUDIO_STREAMS;++i) if(!streams[i].jitter) { s=&streams[i]; break; }
    if(!s || stream_generation==UINT64_MAX || rate!=(int)geometry.rate || bpf!=(int)(geometry.channels*2)) err=kStateErr;
    else if(!new_q) err=kUnsupportedErr;
    else {
        s->queue=new_q; new_q=NULL;
        s->format=format; s->eff_latency=eff_latency; s->geometry=geometry; s->instance_id=++stream_generation;
        s->generation=s->instance_id; s->jitter=jitter;
#if ENABLE_LOGGING
        s->trace=new_trace; new_trace=NULL;
#endif
    }
    pthread_mutex_unlock(&lock);
    if(err) {
        if(real_jb.free) real_jb.free(jitter);
    }
    stream_mutation_unlock();
    if(new_q)cp_audio_queue_destroy(new_q);
#if ENABLE_LOGGING
    free(new_trace);
#endif
    LOG_INFO(LOG_MODULE,"compressed stream format=%#llx rate=%d bpf=%d latency=%d eff=%u plat=%u status=%d",
             (unsigned long long)format,rate,bpf,latency,eff_latency,plat_ms,err);
    return err;
}
HOOK_EXPORT int RTPJitterBufferPutBusyNode(void *jitter,void *node)
{
    pthread_once(&jb_once,resolve_jb);
    struct stream_ticket ticket=stream_capture(jitter);
    struct stream *s=stream_begin(ticket,&rx_lock);
    if(ticket.stream && !s)return kStateErr;
    /* SocketRecvFrom already queued the authenticated AU before stock's
     * unconditional Swap16Mem. Return this unused native node exactly once.
     * RTPJitterBufferPutFreeNode returns void; return 0 explicitly so the
     * caller (AirPlayReceiverSessionStart @ 0x26548) never frees node twice. */
    int result;
    if(s) {
        if(real_jb.put_free) { real_jb.put_free(jitter,node); result=0; }
        else result=kUnsupportedErr;
        pthread_mutex_unlock(&rx_lock);
    } else {
        result=real_jb.put_busy?real_jb.put_busy(jitter,node):kUnsupportedErr;
    }
    return result;
}
HOOK_EXPORT int RTPJitterBufferRead(void *jitter,void *buffer,size_t bytes)
{
    int result;
    pthread_once(&jb_once,resolve_jb);
    struct stream_ticket ticket=stream_capture(jitter);
    struct stream *s=stream_begin(ticket,&rx_lock);
    if(s) {
        result=bytes%2?kParamErr:cp_audio_queue_read(s->queue,buffer,bytes/2,now_ns());
        pthread_mutex_unlock(&rx_lock); return result;
    }
    if(ticket.stream)return kStateErr; /* Never fall through a stale owned call. */
    return real_jb.read?real_jb.read(jitter,buffer,bytes):kUnsupportedErr;
}
HOOK_EXPORT void RTPJitterBufferFree(void *jitter)
{
    pthread_once(&jb_once,resolve_jb);
    struct stream_ticket ticket=stream_capture(jitter);
    cp_audio_queue *old_queue=NULL;
    cp_audio_codec *old_encoder=NULL;
#if ENABLE_LOGGING
    uint64_t old_format=0;
    unsigned old_rate=0, old_frames=0, old_aus=0, old_bytes=0, old_toc=0;
    uint8_t *old_trace=NULL;
    size_t old_trace_bytes=0;
#endif
    int had_stream=0;
    stream_mutation_lock();
    pthread_mutex_lock(&lock);
    if(!stream_mutation_matches(jitter,ticket)) {
        pthread_mutex_unlock(&lock);stream_mutation_unlock();return;
    }
    struct stream *s=find(jitter);
    if(s) {
        had_stream=1;
        old_queue=s->queue;
        old_encoder=s->encoder;
#if ENABLE_LOGGING
        old_format=s->format;
        old_rate=s->geometry.rate; old_frames=s->geometry.frames;
        old_aus=s->aus; old_bytes=s->au_bytes; old_toc=s->toc;
        old_trace=s->trace; old_trace_bytes=s->trace_bytes;
#endif
        memset(s,0,sizeof(*s));
    }
    pthread_mutex_unlock(&lock);
    if(real_jb.free) real_jb.free(jitter);
    stream_mutation_unlock();
    /* Destroy codec/queue and log stats outside tx_lock/rx_lock so tearing down
     * AltAudio (101) never stalls an active MainHigh (102) QSA read or UDP RX. */
    if(had_stream) {
#if ENABLE_LOGGING
        struct cp_audio_queue_stats st;
        cp_audio_queue_get_stats(old_queue, &st);
        unsigned gap_ms = old_rate ? (unsigned)(((uint64_t)st.gap_frames * 1000u) / old_rate) : 0u;
        LOG_INFO(LOG_MODULE,"stream stats format=%#llx resets=%u late_drops=%u reanchors=%u gaps=%u gap_ms=%u empty=%u max_lead_ms=%u queued_ms=%u tail_silence_ms=%lld",
                 (unsigned long long)old_format,st.resets,st.late_drops,st.reanchors,
                 st.gap_events,gap_ms,st.empty_events,st.max_lead_ms,
                 st.queued_ms,st.had_audio?(long long)st.tail_silence_ms:-1LL);
        LOG_INFO(LOG_MODULE,"stream payload format=%#llx packets=%u bitrate=%u toc=%#x",
                 (unsigned long long)old_format,old_aus,
                 old_aus?(unsigned)((uint64_t)old_bytes*8u*old_rate/((uint64_t)old_aus*old_frames)):0u,old_toc);
        trace_save(old_trace,old_trace_bytes);
#endif
        cp_audio_queue_destroy(old_queue);
        cp_audio_codec_destroy(old_encoder);
    }
}
HOOK_EXPORT void RTPJitterBufferReset(void *jitter)
{
    pthread_once(&jb_once,resolve_jb);
    struct stream_ticket ticket=stream_capture(jitter);
    stream_mutation_lock();
    pthread_mutex_lock(&lock);
    if(!stream_mutation_matches(jitter,ticket)) {
        pthread_mutex_unlock(&lock);stream_mutation_unlock();return;
    }
    struct stream *s=find(jitter);
    if(s && stream_generation==UINT64_MAX) {
        pthread_mutex_unlock(&lock);stream_mutation_unlock();return;
    }
    if(s)s->generation=++stream_generation;
    pthread_mutex_unlock(&lock);
    if(s) {
        cp_audio_queue_reset(s->queue); cp_audio_codec_reset(s->encoder);
        s->input_frames=0;
    }
    if(real_jb.reset) real_jb.reset(jitter);
    stream_mutation_unlock();
}
int cp_wireless_audio_receive(void *jitter,uint32_t timestamp,const void *au,size_t length)
{
    int err=kStateErr;
    struct stream *s=stream_begin(stream_capture(jitter),&rx_lock);
    if(s) {
        uint64_t now=now_ns();
#if ENABLE_LOGGING
        trace_au(s,timestamp,au,length,now);
#endif
        err=cp_audio_queue_put(s->queue,timestamp,au,length,now);
    }
    if(s)pthread_mutex_unlock(&rx_lock);
    return err;
}
int cp_wireless_audio_encode(void *jitter,uint32_t timestamp,const uint8_t *pcm_be,
                             size_t length,cp_audio_emit emit,void *context)
{
    int err=kStateErr;
    size_t i;
    uint8_t au[CP_AUDIO_AU_MAX];
    if(!pcm_be || length%2 || !emit) return kParamErr;
    struct stream *s=stream_begin(stream_capture(jitter),&tx_lock);
    if(!s)return err;
    if(!s->geometry.opus) goto exit;
    if(!s->encoder) s->encoder=cp_audio_codec_create(s->format,1);
    if(!s->encoder) goto exit;
    if(s->input_frames && s->input_timestamp+s->input_frames!=timestamp) {
        s->input_frames=0; cp_audio_codec_reset(s->encoder);
    }
    err=0;
    for(i=0;i<length;i+=2) {
        if(!s->input_frames) s->input_timestamp=timestamp+(uint32_t)(i/2);
        s->input_pcm[s->input_frames++]=(int16_t)(((uint16_t)pcm_be[i]<<8)|pcm_be[i+1]);
        if(s->input_frames==s->geometry.frames) {
            int n=cp_audio_codec_encode(s->encoder,s->input_pcm,s->input_frames,au,sizeof(au));
            s->input_frames=0;
            if(n<=0 || emit(context,au,(size_t)n,s->input_timestamp)) { err=kStateErr; break; }
        }
    }
exit:
    pthread_mutex_unlock(&tx_lock);
    return err;
}
