/* One capability source for stock210 /info and every Bonjour TXT rebuild.
 * Keep stock sourceVersion/deviceID/display identity. Private 280 CF objects
 * must never enter these dictionaries.
 * See docs/wireless-carplay/STOCK210_RECEIVER_LIFECYCLE.md. */
#include "wireless_hook.h"
#include "stock210_abi.h"
#include "advertisement.h"
#include "pairing.h"
#include "audio_stream.h"
#include "../audio/buffered_wireless.h"
DEFINE_LOG_MODULE(WADVERT);

static struct {
    void *(*string)(void *, const char *, unsigned);
    void (*release)(const void *);
    void *(*get)(const void *, const void *);
    unsigned char (*equal)(const void *, const void *);
    uint32_t (*type)(const void *), (*dict_type)(void), (*array_type)(void);
    int64_t (*integer)(void *, const void *, int *);
    int (*set_integer)(void *, const void *, int64_t);
    int (*set_string)(void *, const void *, const char *, size_t);
    void (*set_value)(void *, const void *, const void *);
    void (*remove)(void *, const void *);
    int (*count)(const void *);
    void *(*at)(const void *, int);
    void (*remove_at)(void *, int);
    void *(*create)(void *,int,const void *,const void *);
    void *(*array_create)(void *, int, const void *);
    void (*append)(void *,const void *);
    void *keys, *values, *arr_cb;
    void *features, *pi, *audio, *audio_latencies, *type_key, *audio_type_key;
    void *at_media, *at_default;
    void *input, *output, *input_ext, *output_ext, *input_latency, *output_latency;
    int ready;
} cf;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static void resolve(void)
{
#define R(member,name) do { HOOK_LOAD_SYM(cf.member,RTLD_NEXT,name); if(!cf.member)return; } while (0)
    R(string,"CFStringCreateWithCString"); R(release,"CFRelease");
    R(get,"CFDictionaryGetValue"); R(equal,"CFEqual");
    R(type,"CFGetTypeID"); R(dict_type,"CFDictionaryGetTypeID"); R(array_type,"CFArrayGetTypeID");
    R(integer,"CFDictionaryGetInt64"); R(set_integer,"CFDictionarySetInt64");
    R(set_string,"CFDictionarySetCString"); R(set_value,"CFDictionarySetValue");
    R(remove,"CFDictionaryRemoveValue");
    R(count,"CFArrayGetCount"); R(at,"CFArrayGetValueAtIndex");
    R(remove_at,"CFArrayRemoveValueAtIndex");
    R(create,"CFDictionaryCreateMutable"); R(array_create,"CFArrayCreateMutable");
    R(append,"CFArrayAppendValue");
    R(keys,"kCFLDictionaryKeyCallBacksCFLTypes"); R(values,"kCFLDictionaryValueCallBacksCFLTypes");
    R(arr_cb,"kCFLArrayCallBacksCFLTypes");
#undef R
#define K(member,name) cf.member=cf.string(NULL,name,0x08000100); if(!cf.member)return
    K(features,"features"); K(pi,"pi"); K(audio,"audioFormats");
    K(audio_latencies,"audioLatencies"); K(type_key,"type"); K(audio_type_key,"audioType");
    K(at_media,"media"); K(at_default,"default");
    K(input,"audioInputFormats"); K(output,"audioOutputFormats");
    K(input_ext,"audioInputFormatsExtended"); K(output_ext,"audioOutputFormatsExtended");
    K(input_latency,"inputLatencyMicros"); K(output_latency,"outputLatencyMicros");
#undef K
    cf.ready=1;
}
int cp_advertisement_available(void)
{ pthread_once(&once,resolve); return cf.ready; }

static uint64_t supported_features(uint64_t features)
{
    /* Retain bit26: stock MFi-SAP
     * is real and is also used by client authentication selection. */
    features &= ~((UINT64_C(1)<<20) | (UINT64_C(1)<<22));
    if(cp_wireless_audio_enabled() && (cp_audio_codec_formats()&CP_AUDIO_AAC))
        features|=UINT64_C(1)<<20;
    return features | CP_WIRELESS_FEATURES;
}

HOOK_EXPORT uint64_t AirPlayGetFeatures(void)
{
    typedef uint64_t (*fn)(void);
    fn real=(fn)dlsym(RTLD_NEXT,"AirPlayGetFeatures");
    uint64_t value=real?real():0;
    return carplay_wireless_receiver_ready() ? supported_features(value) : value;
}

/* In stock210 this exact call writes srcvers at the end of TXT construction.
 * Extending the record here covers Register, UpdateRecord AND /info's txtAirPlay
 * data, without owning DNSServiceRef lifetimes or intercepting other services. */
HOOK_EXPORT int TXTRecordSetValue(void *record,const char *name,uint8_t length,const void *value)
{
    typedef int (*fn)(void *,const char *,uint8_t,const void *);
    fn real=(fn)dlsym(RTLD_NEXT,"TXTRecordSetValue");
    int result=real?real(record,name,length,value):-65537;
    if(!result && cp210_callsite(__builtin_return_address(0),0x211cc) &&
       name && !strcmp(name,"srcvers") && length==6 && value &&
       !memcmp(value,"210.81",6) && carplay_wireless_receiver_ready()) {
        char id[CP_PAIR_ID_MAX+1];
        result=carplay_wireless_copy_pairing_identity(id,sizeof(id),NULL);
        if(!result)result=real(record,"pi",(uint8_t)strlen(id),id);
        if(result)cp_wireless_advertisement_failed();
    }
    return result;
}

static int64_t reported_media_output_latency_us(void)
{
    if(spa_audio_reported_output_latency_us) return spa_audio_reported_output_latency_us();
    const char *v=getenv("AUDIO_REPORT_EXTRA_LATENCY_ONLY");
    if(v && atoi(v)!=0) return 0;
    const char *amp=getenv("AUDIO_EXTERNAL_AMP");
    const char *spa=getenv("AUDIO_SPATIAL");
    const char *atm=getenv("AUDIO_SPATIAL_ATMOS");
    if(amp && atoi(amp)!=0 && ((spa && atoi(spa)!=0) || (atm && atoi(atm)!=0)))
        return 180000;
    return 80000;
}

static void append_latency_entry(void *latencies,int64_t type,const char *audio_type,
                                 int64_t in_us,int64_t out_us)
{
    void *entry=cf.create(NULL,0,cf.keys,cf.values);
    if(!entry)return;
    if(type>=0) cf.set_integer(entry,cf.type_key,type);
    if(audio_type) cf.set_string(entry,cf.audio_type_key,audio_type,strlen(audio_type));
    cf.set_integer(entry,cf.input_latency,in_us);
    cf.set_integer(entry,cf.output_latency,out_us);
    cf.append(latencies,entry);
    cf.release(entry);
}

static void upsert_latency_entry(void *latencies,int64_t type,const char *audio_type,
                                 void *audio_type_cf,int64_t in_us,int64_t out_us)
{
    long j;
    for(j=cf.count(latencies);j-- > 0;) {
        void *entry=cf.at(latencies,j);
        int err=0;
        if(!entry || cf.type(entry)!=cf.dict_type())continue;
        int64_t t=cf.integer(entry,cf.type_key,&err);
        if(err || t!=type)continue;
        void *at=cf.get(entry,cf.audio_type_key);
        if(at && cf.equal(at,audio_type_cf)) cf.remove_at(latencies,j);
    }
    append_latency_entry(latencies,type,audio_type,in_us,out_us);
}

static void update_audio_latencies(void *info,int has_102,int has_103)
{
    int64_t media_out_us=reported_media_output_latency_us();
    void *latencies;
    if(media_out_us<=0)return;
    latencies=cf.get(info,cf.audio_latencies);
    if(!latencies) {
        latencies=cf.array_create(NULL,0,cf.arr_cb);
        if(!latencies)return;
        cf.set_value(info,cf.audio_latencies,latencies);
        cf.release(latencies);
    }
    if(cf.type(latencies)!=cf.array_type())return;
    if(cf.count(latencies)==0) append_latency_entry(latencies,-1,NULL,95000,80000);
    if(media_out_us>80000) {
        upsert_latency_entry(latencies,100,"media",cf.at_media,95000,media_out_us);
        upsert_latency_entry(latencies,100,"default",cf.at_default,95000,media_out_us);
    }
    if(has_102) upsert_latency_entry(latencies,102,"media",cf.at_media,95000,media_out_us);
    if(has_103) upsert_latency_entry(latencies,103,"media",cf.at_media,95000,180000);
}

void cp_advertisement_info(void *session,void *info)
{
    char id[CP_PAIR_ID_MAX+1];
    void *audio;
    uint64_t codecs=0;
    int err=0, has_102=0, has_103=0;
    long i;
    if(!carplay_wireless_receiver_ready())return;
    if(cf.type(info)!=cf.dict_type() ||
       carplay_wireless_copy_pairing_identity(id,sizeof(id),NULL))goto failed;
    audio=cf.get(info,cf.audio);
    if(!audio || cf.type(audio)!=cf.array_type())goto failed;
    if(cp_wireless_audio_enabled()) {
        codecs=cp_audio_codec_formats();
        LOG_INFO(LOG_MODULE,"wireless audio codecs=%#llx",(unsigned long long)codecs);
        /* Wireless main-media needs AAC-LC independently of the voice codec.
         * A linked symbol or a format string is not an available decoder. */
        if(!(codecs&CP_AUDIO_AAC))goto failed;
    }
    /* Preserve the audio module's negotiated buffered descriptor verbatim:
     * extended indices, APAC/AAC selection and PCM6 are shared with wired. */
    for(i=cf.count(audio);i-- > 0;) {
        void *entry=cf.at(audio,i);
        uint64_t input=0, output=0;
        if(!entry || cf.type(entry)!=cf.dict_type())goto failed;
        int64_t type=cf.integer(entry,cf.type_key,&err);
        if(!err && type==103 && spa_buffered_wireless_offer &&
           spa_buffered_wireless_offer(session)) { has_103=1; continue; }
        if(err || (type!=100 && type!=101)) { cf.remove_at(audio,i);continue; }
        /* /info may reuse its mutable capability objects. Preserve our own
         * already-normalized Opus masks on a repeated final pass. */
        uint64_t voice_source=CP_WIRELESS_PCM16|(codecs&CP_AUDIO_OPUS);
        if(cf.get(entry,cf.input))input=(uint64_t)cf.integer(entry,cf.input,NULL)&voice_source;
        if(cf.get(entry,cf.output))output=(uint64_t)cf.integer(entry,cf.output,NULL)&voice_source;
        if(cp_wireless_audio_enabled()) {
            /* iOS's wireless filter excludes the legacy PCM bits. Advertise
             * one compression family for voice, separately from media.
             * When audio_hook upgraded type=100 voice input to 24 kHz-only
             * (0x40, patched deva without stock 16 kHz bit 4), drop 16 kHz Opus
             * (bit 28) so wireless telephony negotiates 24 kHz Opus in both
             * directions (matching wired 24 kHz PCM and patched tel2_dio_phone)
             * instead of falling back to 16 kHz SILK wideband (#192). */
            uint64_t opus_mask=codecs&CP_AUDIO_OPUS;
            if(type==100 &&
               (input&((UINT64_C(1)<<6)|CP_AUDIO_OPUS_24K)) &&
               !(input&((UINT64_C(1)<<4)|CP_AUDIO_OPUS_16K)))
                opus_mask&=~CP_AUDIO_OPUS_16K;
            input=input?opus_mask:0;
            output=output?opus_mask:0;
        }
        if(!input && !output) { cf.remove_at(audio,i);continue; }
        if(input) { if(cf.set_integer(entry,cf.input,(int64_t)input))goto failed; } else cf.remove(entry,cf.input);
        if(output) { if(cf.set_integer(entry,cf.output,(int64_t)output))goto failed; } else cf.remove(entry,cf.output);
        cf.remove(entry,cf.input_ext); cf.remove(entry,cf.output_ext);
    }
    if(codecs) {
        if(!cf.count(audio))goto failed;
        void *media=cf.create(NULL,0,cf.keys,cf.values);
        if(!media)goto failed;
        /* Wireless realtime media is wire102/MainHigh, aliased to native100.
         * Prefer 48 kHz AAC-LC only when supported so mpl5_dio_ent opens at
         * native 48 kHz (avoiding QSA 44.1->48 resampling and allowing 6ch
         * widening + realtime 5.1 SCENE upmix). Buffered103 and telephony keep
         * their own independent contracts. */
        uint64_t aac_out=(codecs&CP_AUDIO_AAC_48K)?CP_AUDIO_AAC_48K:(codecs&CP_AUDIO_AAC);
        if(cf.set_integer(media,cf.type_key,102) ||
           cf.set_integer(media,cf.output,(int64_t)aac_out)) { cf.release(media);goto failed; }
        cf.remove(media,cf.input);
        cf.append(audio,media);cf.release(media);
        has_102=1;
    }
    if(!cf.count(audio) || cf.set_string(info,cf.pi,id,strlen(id)))goto failed;
    update_audio_latencies(info,has_102,has_103);
    if(cf.set_integer(info,cf.features,(int64_t)supported_features((uint64_t)cf.integer(info,cf.features,NULL))))goto failed;
    return;
failed:
    cp_wireless_advertisement_failed();
    cf.remove(info,cf.pi);
    cf.set_integer(info,cf.features,(int64_t)((uint64_t)cf.integer(info,cf.features,NULL)&~CP_WIRELESS_FEATURES));
}
