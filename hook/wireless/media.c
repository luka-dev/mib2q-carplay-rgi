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
#include <sys/ioctl.h>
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
    int is_speech;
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
enum {
    CP_EVENTS_STALL_FIRST_MS = 2000u,
    CP_EVENTS_STALL_REPEAT_MS = 5000u,
    CP_EVENTS_STALL_MAX_LOGS = 60u,
    CP_EVENTS_SLOW_RTT_MS = 1000u
};
struct event_slot {
    int used, fd;
    uint64_t slot_gen;
    void *session;
    uint64_t session_gen;
    int retired;
    int recovery_fired;
    int shut_down;
    cp_pair_connection *transport;
    uint32_t seq;
    uint32_t completed;
    uint32_t max_rtt_ms;
    uint32_t tx_eagain;
    uint32_t rx_eagain;
    uint32_t stall_log_count;
    int in_flight;
    int write_done;
    uint64_t req_start_ms;
    uint64_t write_done_ms;
    uint64_t last_stall_log_ms;
    uint64_t last_non200_log_ms;
    char kind[40];
};
static struct event_slot events[SESSIONS];
static uint64_t event_slot_gen_seq;
static int event_fds[SESSIONS] = { -1, -1, -1, -1, -1, -1, -1, -1 };
static unsigned event_active_count;
static uint64_t event_io_enter_ms;
static int event_io_op; /* 0=idle, 1=read, 2=write, 3=close */
static uint64_t event_busy_last_log_ms;
static uint64_t media_now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * UINT64_C(1000) + (uint64_t)ts.tv_nsec / UINT64_C(1000000);
}
static int maybe_event_fd(int fd)
{
    if (fd < 0 || !__atomic_load_n(&event_active_count, __ATOMIC_ACQUIRE))
        return 0;
    for (unsigned i = 0; i < SESSIONS; ++i) {
        if (__atomic_load_n(&event_fds[i], __ATOMIC_ACQUIRE) == fd)
            return 1;
    }
    return 0;
}
static uint64_t bplist_be_u(const uint8_t *p, unsigned width)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < width; ++i) v = (v << 8) | p[i];
    return v;
}
static int bplist_obj_offset(const uint8_t *buf, size_t len, uint64_t obj,
                             uint64_t num_objs, uint64_t off_table, unsigned off_size,
                             size_t *out_off)
{
    if (!off_size || off_size > 8u || obj >= num_objs || off_table > len) return -1;
    if (obj > (UINT64_MAX - off_table) / off_size) return -1;
    uint64_t pos = off_table + obj * off_size;
    if (pos > len || off_size > len - pos) return -1;
    uint64_t off = bplist_be_u(buf + pos, off_size);
    if (off < 8u || off >= off_table) return -1;
    *out_off = (size_t)off;
    return 0;
}
static int bplist_read_len(const uint8_t *buf, size_t limit, size_t pos,
                           uint8_t low_nib, size_t *out_val, size_t *out_next)
{
    if (low_nib < 0x0Fu) {
        *out_val = (size_t)low_nib;
        *out_next = pos;
        return 0;
    }
    if (pos >= limit) return -1;
    uint8_t marker = buf[pos++];
    if ((marker & 0xF0u) != 0x10u) return -1;
    unsigned exp = marker & 0x0Fu;
    if (exp > 3u) return -1;
    unsigned width = 1u << exp;
    if (width > limit - pos) return -1;
    uint64_t v = bplist_be_u(buf + pos, width);
    if (v > (uint64_t)limit) return -1;
    *out_val = (size_t)v;
    *out_next = pos + width;
    return 0;
}
static int bplist_read_ascii(const uint8_t *buf, size_t limit, size_t off,
                             const uint8_t **out_ptr, size_t *out_len)
{
    if (off >= limit) return -1;
    uint8_t marker = buf[off];
    if ((marker & 0xF0u) != 0x50u) return -1;
    size_t slen = 0, next = 0;
    if (bplist_read_len(buf, limit, off + 1u, marker & 0x0Fu, &slen, &next) != 0) return -1;
    if (slen > limit - next) return -1;
    *out_ptr = buf + next;
    *out_len = slen;
    return 0;
}
/* Bounded zero-allocation extractor for the top-level binary-plist "type"
 * command name (e.g. hidSendReport, changeModes, requestUI, iAPSendMessage).
 * Never logs payload contents, URLs, phone numbers or HID report bytes. */
static int cp_media_extract_bplist_type(const uint8_t *buf, size_t len,
                                        char *out, size_t out_cap)
{
    if (!buf || len < 40u || !out || out_cap < 8u) return 0;
    if (memcmp(buf, "bplist00", 8u) != 0) return 0;
    const uint8_t *tr = buf + (len - 32u);
    unsigned off_size = tr[6];
    unsigned ref_size = tr[7];
    uint64_t num_objs = bplist_be_u(tr + 8u, 8u);
    uint64_t top_obj = bplist_be_u(tr + 16u, 8u);
    uint64_t off_table = bplist_be_u(tr + 24u, 8u);
    if (!off_size || off_size > 8u || !ref_size || ref_size > 8u) return 0;
    if (!num_objs || num_objs > 4096u || top_obj >= num_objs) return 0;
    if (off_table < 8u || off_table > len - 32u) return 0;
    if (num_objs > ((len - 32u) - off_table) / off_size) return 0;
    size_t limit = (size_t)off_table;
    size_t dict_off = 0;
    if (bplist_obj_offset(buf, len, top_obj, num_objs, off_table, off_size, &dict_off) != 0)
        return 0;
    if (dict_off >= limit || (buf[dict_off] & 0xF0u) != 0xD0u) return 0;
    size_t entries = 0, pos = 0;
    if (bplist_read_len(buf, limit, dict_off + 1u, buf[dict_off] & 0x0Fu, &entries, &pos) != 0)
        return 0;
    if (entries == 0u || entries > 64u) return 0;
    if (entries > (limit - pos) / (2u * ref_size)) return 0;
    size_t keys_base = pos;
    size_t vals_base = pos + entries * ref_size;
    for (size_t i = 0; i < entries; ++i) {
        uint64_t kref = bplist_be_u(buf + keys_base + i * ref_size, ref_size);
        uint64_t vref = bplist_be_u(buf + vals_base + i * ref_size, ref_size);
        size_t koff = 0, voff = 0;
        const uint8_t *kp = NULL, *vp = NULL;
        size_t klen = 0, vlen = 0;
        if (bplist_obj_offset(buf, len, kref, num_objs, off_table, off_size, &koff) != 0)
            continue;
        if (bplist_read_ascii(buf, limit, koff, &kp, &klen) != 0)
            continue;
        if (klen != 4u || memcmp(kp, "type", 4u) != 0)
            continue;
        if (bplist_obj_offset(buf, len, vref, num_objs, off_table, off_size, &voff) != 0)
            return 0;
        if (bplist_read_ascii(buf, limit, voff, &vp, &vlen) != 0 || vlen == 0u)
            return 0;
        size_t w = 0;
        const char prefix[] = "cmd:";
        for (size_t p = 0; p < sizeof(prefix) - 1u && w + 1u < out_cap; ++p)
            out[w++] = prefix[p];
        for (size_t p = 0; p < vlen && w + 1u < out_cap; ++p) {
            uint8_t ch = vp[p];
            if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.')
                out[w++] = (char)ch;
            else
                out[w++] = '?';
        }
        out[w] = '\0';
        return 1;
    }
    return 0;
}
static void cp_media_extract_event_kind(const struct iovec *vecs, int count,
                                        char *out, size_t out_cap)
{
    if (!out || out_cap == 0u) return;
    snprintf(out, out_cap, "unknown");
    if (!vecs || count <= 0 || !vecs[0].iov_base || vecs[0].iov_len == 0u) return;
    /* Check body iovec first (standard HTTPClient layout: iov[0]=header, iov[1]=bplist). */
    for (int v = 1; v < count; ++v) {
        if (vecs[v].iov_base && vecs[v].iov_len >= 40u &&
            cp_media_extract_bplist_type((const uint8_t *)vecs[v].iov_base,
                                         vecs[v].iov_len, out, out_cap)) {
            return;
        }
    }
    /* Check inline body after CRLFCRLF in iov[0] (bounded to max HTTP header). */
    const uint8_t *h = (const uint8_t *)vecs[0].iov_base;
    size_t hlen = vecs[0].iov_len;
    size_t scan_limit = hlen > 8192u ? 8192u : hlen;
    for (size_t i = 0; i + 4u <= scan_limit; ++i) {
        if (h[i] == '\r' && h[i + 1u] == '\n' && h[i + 2u] == '\r' && h[i + 3u] == '\n') {
            if (hlen - (i + 4u) >= 40u &&
                cp_media_extract_bplist_type(h + i + 4u, hlen - (i + 4u), out, out_cap)) {
                return;
            }
            break;
        }
    }
    /* Fall back to sanitized HTTP request line "METHOD /path". */
    size_t w = 0;
    int spaces = 0;
    for (size_t i = 0; i < hlen && w + 1u < out_cap; ++i) {
        uint8_t ch = h[i];
        if (ch == '\r' || ch == '\n') break;
        if (ch == ' ') {
            if (++spaces >= 2) break;
            out[w++] = ' ';
        } else if (ch >= 0x21u && ch <= 0x7Eu) {
            out[w++] = (char)ch;
        } else {
            out[w++] = '?';
        }
    }
    if (w > 0u) out[w] = '\0';
}
static int cp_media_parse_http_status(const void *message)
{
    if (!message) return 0;
    size_t hlen = cp210_get(message, CP210_MSG_HEADER_LENGTH);
    if (hlen < 12u) return 0;
    if (hlen > 8192u) hlen = 8192u;
    const uint8_t *p = (const uint8_t *)message + CP210_MSG_HEADER;
    size_t i = 0;
    while (i < hlen && p[i] != ' ' && p[i] != '\r' && p[i] != '\n') ++i;
    while (i < hlen && p[i] == ' ') ++i;
    if (i + 3u > hlen) return 0;
    if (p[i] < '0' || p[i] > '9' || p[i + 1u] < '0' || p[i + 1u] > '9' ||
        p[i + 2u] < '0' || p[i + 2u] > '9')
        return 0;
    return (p[i] - '0') * 100 + (p[i + 1u] - '0') * 10 + (p[i + 2u] - '0');
}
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
    HOOK_LOAD_SYM(libc.close_fn, RTLD_NEXT, "close");
    HOOK_LOAD_SYM(libc.http_client_create, RTLD_NEXT, "HTTPClientCreateWithSocket");
    HOOK_LOAD_SYM(libc.screen_set_sec, RTLD_NEXT, "AirPlayReceiverSessionScreen_SetSecurityInfo");
    HOOK_LOAD_SYM(libc.screen_process, RTLD_NEXT, "AirPlayReceiverSessionScreen_ProcessFrames");
    HOOK_LOAD_SYM(libc.socket_recv_from, RTLD_NEXT, "SocketRecvFrom");
    HOOK_LOAD_SYM(libc.sendto_fn, RTLD_NEXT, "sendto");
}
static void erase(void *p, size_t n) { volatile uint8_t *b=p; while (n--) *b++=0; }
static void nonce_bytes(uint64_t value, uint8_t out[8])
{ unsigned i; for (i=0;i<8;++i) out[i]=(uint8_t)(value>>(8*i)); }

/* Stock CFLite only; none of these are namespaced 280 objects. */
static struct {
    void *(*string)(void *, const char *, unsigned);
    void (*release)(const void *);
    void *(*get)(const void *, const void *);
    uint32_t (*type)(const void *), (*dict_type)(void), (*array_type)(void), (*str_type)(void);
    int (*count)(const void *);
    void *(*at)(const void *, int);
    int64_t (*integer)(void *, const void *, int *);
    int (*set_integer)(void *, const void *, int64_t);
    void (*remove)(void *, const void *);
    void *(*parse)(const void *, size_t, uint32_t, uint32_t, int *);
    void *(*serialize)(void *, const void *, int, uint32_t, void **);
    const uint8_t *(*bytes)(const void *);
    int (*length)(const void *);
    int (*body_length)(void *, size_t);
    uint8_t (*str_cstr)(const void *, char *, int, unsigned);
    int ready;
} cf;
static pthread_once_t cf_once = PTHREAD_ONCE_INIT;
static void resolve_cf(void)
{
#define RESOLVE(member,name) do { HOOK_LOAD_SYM(cf.member,RTLD_NEXT,name); if (!cf.member) return; } while (0)
    RESOLVE(string,"CFStringCreateWithCString"); RESOLVE(release,"CFRelease");
    RESOLVE(get,"CFDictionaryGetValue"); RESOLVE(type,"CFGetTypeID");
    RESOLVE(dict_type,"CFDictionaryGetTypeID"); RESOLVE(array_type,"CFArrayGetTypeID");
    RESOLVE(count,"CFArrayGetCount"); RESOLVE(at,"CFArrayGetValueAtIndex");
    RESOLVE(integer,"CFDictionaryGetInt64"); RESOLVE(set_integer,"CFDictionarySetInt64");
    RESOLVE(remove,"CFDictionaryRemoveValue"); RESOLVE(parse,"CFCreateWithPlistBytes");
    RESOLVE(serialize,"CFPropertyListCreateData"); RESOLVE(bytes,"CFDataGetBytePtr");
    RESOLVE(length,"CFDataGetLength"); RESOLVE(body_length,"HTTPMessageSetBodyLength");
#undef RESOLVE
    HOOK_LOAD_SYM(cf.str_type,RTLD_NEXT,"CFStringGetTypeID");
    HOOK_LOAD_SYM(cf.str_cstr,RTLD_NEXT,"CFStringGetCString");
    cf.ready=1;
}
static void *key(const char *s) { return cf.string(NULL,s,0x08000100); }
static void *get(void *dict,const char *name)
{ if(!dict || cf.type(dict)!=cf.dict_type())return NULL; void *k=key(name), *v=k?cf.get(dict,k):NULL; if(k)cf.release(k); return v; }
static int64_t number(void *dict,const char *name,int *err)
{ if(!dict || cf.type(dict)!=cf.dict_type()){if(err)*err=kParamErr;return 0;} void *k=key(name); int64_t n=0; if(k){n=cf.integer(dict,k,err);cf.release(k);}else if(err)*err=kNoMemoryErr; return n; }
static int string_is(void *dict,const char *name,const char *want)
{
    char text[32]={0};
    void *v=get(dict,name);
    if(!v || !cf.str_type || !cf.str_cstr || cf.type(v)!=cf.str_type())return 0;
    return cf.str_cstr(v,text,(int)sizeof(text),0x08000100) && !strcmp(text,want);
}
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
int cp_media_audio_lookup(void *jitter, struct cp_media_audio_info *out)
{
    int found=0;
    unsigned i,j;
    if(out)memset(out,0,sizeof(*out));
    if(!jitter || !out)return 0;
    pthread_mutex_lock(&media_lock);
    for(i=0;i<SESSIONS && !found;++i) {
        if(!sessions[i].owner || sessions[i].retired || !sessions[i].session)continue;
        for(j=0;j<2;++j) {
            const struct media_stream *s=&sessions[i].streams[j];
            if(s->active &&
               (uint8_t *)sessions[i].session+(j?S_ALT:S_MAIN)+32==(uint8_t *)jitter) {
                out->format=s->audio_format;
                out->latency_ms=s->audio_latency_ms;
                out->is_alt=(j==1);
                out->is_main_high=(j==0 && s->wire_type==102);
                out->is_speech=(j==0 && s->is_speech);
                found=1;
                break;
            }
        }
    }
    pthread_mutex_unlock(&media_lock);
    return found;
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
            if(!cf.str_cstr || !uobj || !cf.str_cstr(uobj,ubuf,(int)sizeof(ubuf),0x08000100) ||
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
        s->is_speech=type==100 && string_is(desc,"audioType","speechRecognition");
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
static void retire_events_for_gen(uint64_t session_gen)
{
    if (!session_gen || !__atomic_load_n(&event_active_count, __ATOMIC_ACQUIRE))
        return;
    pthread_mutex_lock(&event_lock);
    for (unsigned i = 0; i < SESSIONS; ++i) {
        if (events[i].used && events[i].session_gen == session_gen)
            events[i].retired = 1;
    }
    pthread_mutex_unlock(&event_lock);
}
void cp_media_teardown(void *session,void *request,int reason)
{
    unsigned i;
    cp_mainhigh_control *to_destroy[STREAMS];
    unsigned destroy_count=0;
    uint64_t retire_events_gen=0;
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
        if(!request){
            m->retired=1;
            retire_events_gen=m->generation;
            erase(m->event_read,32);erase(m->event_write,32);
        }
    }
    media_mutation_unlock();
    if(retire_events_gen)retire_events_for_gen(retire_events_gen);
    destroy_mh_controls(to_destroy, destroy_count);
}
void cp_media_forget(void *owner)
{
    unsigned i;
    cp_mainhigh_control *to_destroy[STREAMS];
    unsigned destroy_count=0;
    uint64_t retire_events_gen=0;
    struct media_ticket ticket=media_capture(owner,1);
    if(!ticket.session)return;
    media_mutation_lock();
    if(media_matches(ticket)) {
        for(i=0;i<STREAMS;++i)
            if(ticket.session->streams[i].mh_ctrl)
                to_destroy[destroy_count++]=ticket.session->streams[i].mh_ctrl;
        retire_events_gen=ticket.generation;
        erase(ticket.session,sizeof(*ticket.session));
    }
    media_mutation_unlock();
    if(retire_events_gen)retire_events_for_gen(retire_events_gen);
    destroy_mh_controls(to_destroy, destroy_count);
}

/* Caller holds event_lock. */
static void evict_event_fd_locked(int fd)
{
    if (fd < 0) return;
    for (unsigned j = 0; j < SESSIONS; ++j) {
        if (events[j].used && events[j].fd == fd) {
            cp_pair_connection_free(events[j].transport);
            memset(&events[j], 0, sizeof(events[j]));
            __atomic_store_n(&event_fds[j], -1, __ATOMIC_RELEASE);
            if (__atomic_load_n(&event_active_count, __ATOMIC_RELAXED))
                __atomic_fetch_sub(&event_active_count, 1u, __ATOMIC_RELEASE);
        }
    }
}
void cp_media_evict_event_fd(int fd)
{
    if (!maybe_event_fd(fd)) return;
    if (pthread_mutex_trylock(&event_lock) != 0) return;
    evict_event_fd_locked(fd);
    pthread_mutex_unlock(&event_lock);
}
/* Events share stock HTTP message machinery but have their own transport. */
HOOK_EXPORT int HTTPClientCreateWithSocket(void **out,int fd)
{
    uint8_t r[32],w[32];
    unsigned i, sess_idx=0, slot=SESSIONS;
    int matched=0,err;
    void *matched_session=NULL;
    uint64_t matched_gen=0;
    pthread_once(&libc_once,resolve_libc);
    if(!libc.http_client_create)return kUnsupportedErr;
    pthread_mutex_lock(&media_lock);
    for(i=0;i<SESSIONS;++i)if(sessions[i].owner && !sessions[i].retired &&
        (uint8_t *)out==(uint8_t *)sessions[i].session+S_EVENT_CLIENT){
        memcpy(r,sessions[i].event_read,32);memcpy(w,sessions[i].event_write,32);
        matched_session=sessions[i].session;
        matched_gen=sessions[i].generation;
        sess_idx=i;
        matched=1;break;
    }
    pthread_mutex_unlock(&media_lock);
    if(!matched)return libc.http_client_create(out,fd);
    cp_pair_connection *transport=NULL;
    err=cp_pair_transport_create(fd,r,w,&transport);
    erase(r,32);erase(w,32);
    if(err)return err;
    uint64_t reg_gen=0;
    /* Revalidate session liveness under media_lock -> event_lock (strict DAG)
     * so full teardown / forget can never race ahead of slot registration. */
    pthread_mutex_lock(&media_lock);
    int still_live=(sessions[sess_idx].owner && !sessions[sess_idx].retired &&
                    sessions[sess_idx].session==matched_session &&
                    sessions[sess_idx].generation==matched_gen);
    if(still_live) {
        pthread_mutex_lock(&event_lock);
        evict_event_fd_locked(fd);
        for(i=0;i<SESSIONS;++i)if(!events[i].used){slot=i;break;}
        if(slot==SESSIONS) {
            err=kNoResourcesErr;
        } else {
            int nodelay=1;
            (void)setsockopt(fd,IPPROTO_TCP,TCP_NODELAY,&nodelay,sizeof(nodelay));
            memset(&events[slot],0,sizeof(events[slot]));
            reg_gen=++event_slot_gen_seq;
            events[slot].used=1;events[slot].fd=fd;events[slot].slot_gen=reg_gen;
            events[slot].session=matched_session;events[slot].session_gen=matched_gen;
            events[slot].transport=transport;
            transport=NULL;
            __atomic_store_n(&event_fds[slot],fd,__ATOMIC_RELEASE);
            __atomic_fetch_add(&event_active_count,1u,__ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&event_lock);
    } else {
        err=kStateErr;
    }
    pthread_mutex_unlock(&media_lock);
    if(err){
        if(transport)cp_pair_connection_free(transport);
        return err;
    }
    err=libc.http_client_create(out,fd);
    if(err){
        pthread_mutex_lock(&event_lock);
        if(events[slot].used && events[slot].fd==fd && events[slot].slot_gen==reg_gen){
            cp_pair_connection_free(events[slot].transport);memset(&events[slot],0,sizeof(events[slot]));
            __atomic_store_n(&event_fds[slot],-1,__ATOMIC_RELEASE);
            if(__atomic_load_n(&event_active_count,__ATOMIC_RELAXED))
                __atomic_fetch_sub(&event_active_count,1u,__ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&event_lock);
    }
    return err;
}
/* Keep total request age for diagnostics. A successful flush starts the
 * reply wait exactly once. EAGAIN on either side cannot extend a deadline. */
static uint64_t event_write_ms(const struct event_slot *ev)
{
    return ev->write_done && ev->write_done_ms > ev->req_start_ms
        ? ev->write_done_ms - ev->req_start_ms : 0;
}
int cp_media_event_read(int fd,void *message,int *result)
{
    unsigned i;int handled=0;
    int log_done=0, log_err=0, status=0, err_rc=0;
    uint32_t seq=0, tx_eagain=0, rx_eagain=0, completed=0;
    uint64_t rtt_ms=0, write_ms=0, wait_ms=0, age_ms=0;
    char kind[40]={0};
    if(!maybe_event_fd(fd))return 0;
    pthread_mutex_lock(&event_lock);
    for(i=0;i<SESSIONS;++i)if(events[i].used && events[i].fd==fd){
        struct event_slot *ev=&events[i];
        uint64_t enter_ms=media_now_ms();
        __atomic_store_n(&event_io_op,1,__ATOMIC_RELAXED);
        __atomic_store_n(&event_io_enter_ms,enter_ms,__ATOMIC_RELEASE);
        int rc=cp210_read_message(ev->transport,message);
        uint64_t after_ms=media_now_ms();
        __atomic_store_n(&event_io_enter_ms,0,__ATOMIC_RELEASE);
        __atomic_store_n(&event_io_op,0,__ATOMIC_RELAXED);
        *result=rc;
        if(rc==0) {
            if(ev->in_flight) {
                status=cp_media_parse_http_status(message);
                rtt_ms=after_ms>=ev->req_start_ms?after_ms-ev->req_start_ms:0;
                write_ms=event_write_ms(ev);
                wait_ms=(ev->write_done && after_ms>=ev->write_done_ms)
                    ?after_ms-ev->write_done_ms:rtt_ms;
                if(ev->completed<UINT32_MAX)ev->completed++;
                uint32_t rtt32=rtt_ms>UINT32_MAX?UINT32_MAX:(uint32_t)rtt_ms;
                if(rtt32>ev->max_rtt_ms)ev->max_rtt_ms=rtt32;
                int non200_log = (status>0 && status!=200) &&
                    (!ev->last_non200_log_ms || after_ms<ev->last_non200_log_ms ||
                     after_ms-ev->last_non200_log_ms>=CP_EVENTS_STALL_FIRST_MS);
                if(rtt_ms>=CP_EVENTS_SLOW_RTT_MS || ev->stall_log_count>0 || non200_log) {
                    if(non200_log)ev->last_non200_log_ms=after_ms;
                    log_done=1;
                    seq=ev->seq; tx_eagain=ev->tx_eagain; rx_eagain=ev->rx_eagain;
                    completed=ev->completed;
                    memcpy(kind,ev->kind,sizeof(kind));
                }
                ev->in_flight=0; ev->write_done=0;
                ev->stall_log_count=0; ev->last_stall_log_ms=0;
            }
        } else if(rc==EWOULDBLOCK || rc==EAGAIN) {
            if(ev->in_flight && ev->rx_eagain<UINT32_MAX)ev->rx_eagain++;
        } else {
            if(ev->in_flight) {
                log_err=1; err_rc=rc;
                seq=ev->seq; tx_eagain=ev->tx_eagain; rx_eagain=ev->rx_eagain;
                age_ms=after_ms>=ev->req_start_ms?after_ms-ev->req_start_ms:0;
                memcpy(kind,ev->kind,sizeof(kind));
                ev->in_flight=0; ev->write_done=0;
                ev->stall_log_count=0; ev->last_stall_log_ms=0;
            }
        }
        handled=1;break;
    }
    pthread_mutex_unlock(&event_lock);
    if(log_done) {
        LOG_WARN(LOG_MODULE,
                 "events slow/done fd=%d seq=%u kind=%s status=%d rtt_ms=%llu write_ms=%llu wait_ms=%llu tx_eagain=%u rx_eagain=%u completed=%u",
                 fd, seq, kind, status, (unsigned long long)rtt_ms,
                 (unsigned long long)write_ms, (unsigned long long)wait_ms,
                 tx_eagain, rx_eagain, completed);
    } else if(log_err) {
        LOG_WARN(LOG_MODULE,
                 "events rx error fd=%d seq=%u kind=%s err=%d%s age_ms=%llu tx_eagain=%u rx_eagain=%u",
                 fd, seq, kind, err_rc, ap_status(err_rc),
                 (unsigned long long)age_ms, tx_eagain, rx_eagain);
    }
    (void)status; (void)err_rc; (void)seq; (void)tx_eagain; (void)rx_eagain;
    (void)completed; (void)rtt_ms; (void)write_ms; (void)wait_ms; (void)age_ms; (void)kind;
    return handled;
}
int cp_media_event_write(int fd,struct iovec **vectors,int *count,int *result)
{
    unsigned i;int handled=0;
    int log_err=0, err_rc=0;
    uint32_t seq=0, tx_eagain=0;
    uint64_t age_ms=0;
    char kind[40]={0};
    if(!maybe_event_fd(fd))return 0;
    pthread_mutex_lock(&event_lock);
    for(i=0;i<SESSIONS;++i)if(events[i].used && events[i].fd==fd){
        struct event_slot *ev=&events[i];
        uint64_t enter_ms=media_now_ms();
        if(!ev->in_flight || ev->write_done) {
            ev->seq++;
            ev->in_flight=1; ev->write_done=0;
            ev->req_start_ms=enter_ms; ev->write_done_ms=0;
            ev->tx_eagain=0; ev->rx_eagain=0;
            ev->stall_log_count=0; ev->last_stall_log_ms=0;
            cp_media_extract_event_kind(vectors?*vectors:NULL, count?*count:0,
                                        ev->kind, sizeof(ev->kind));
        }
        __atomic_store_n(&event_io_op,2,__ATOMIC_RELAXED);
        __atomic_store_n(&event_io_enter_ms,enter_ms,__ATOMIC_RELEASE);
        int rc=cp_pair_writev(ev->transport,vectors,count);
        uint64_t after_ms=media_now_ms();
        __atomic_store_n(&event_io_enter_ms,0,__ATOMIC_RELEASE);
        __atomic_store_n(&event_io_op,0,__ATOMIC_RELAXED);
        *result=rc;
        if(rc==0) {
            ev->write_done=1;
            ev->write_done_ms=after_ms;
        } else if(rc==EWOULDBLOCK || rc==EAGAIN) {
            if(ev->tx_eagain<UINT32_MAX)ev->tx_eagain++;
        } else {
            log_err=1; err_rc=rc;
            seq=ev->seq; tx_eagain=ev->tx_eagain;
            age_ms=after_ms>=ev->req_start_ms?after_ms-ev->req_start_ms:0;
            memcpy(kind,ev->kind,sizeof(kind));
            ev->in_flight=0; ev->write_done=0;
            ev->stall_log_count=0; ev->last_stall_log_ms=0;
        }
        handled=1;break;
    }
    pthread_mutex_unlock(&event_lock);
    if(log_err) {
        LOG_WARN(LOG_MODULE,
                 "events tx error fd=%d seq=%u kind=%s err=%d%s age_ms=%llu tx_eagain=%u",
                 fd, seq, kind, err_rc, ap_status(err_rc),
                 (unsigned long long)age_ms, tx_eagain);
    }
    (void)err_rc; (void)seq; (void)tx_eagain; (void)age_ms; (void)kind;
    return handled;
}
void cp_media_events_check_stall(void)
{
    if(!__atomic_load_n(&event_active_count,__ATOMIC_ACQUIRE))return;
    uint64_t now=media_now_ms();
    if(!now)return;
    if(pthread_mutex_trylock(&event_lock)!=0) {
        uint64_t enter_ms=__atomic_load_n(&event_io_enter_ms,__ATOMIC_ACQUIRE);
        int op=__atomic_load_n(&event_io_op,__ATOMIC_RELAXED);
        if(enter_ms && now>=enter_ms && now-enter_ms>=CP_EVENTS_STALL_FIRST_MS) {
            uint64_t last=__atomic_load_n(&event_busy_last_log_ms,__ATOMIC_RELAXED);
            if(!last || now<last || now-last>=CP_EVENTS_STALL_REPEAT_MS) {
                if(__atomic_compare_exchange_n(&event_busy_last_log_ms,&last,now,0,
                                               __ATOMIC_RELAXED,__ATOMIC_RELAXED)) {
                    LOG_WARN(LOG_MODULE,"events lock busy op=%d held_ms=%llu",
                             op,(unsigned long long)(now-enter_ms));
                }
            }
        }
        (void)op;
        return;
    }
    struct {
        int fd, write_done, rx_pending;
        uint32_t seq, tx_eagain, rx_eagain, completed;
        uint64_t age_ms, write_ms;
        char kind[40];
    } snaps[SESSIONS];
    unsigned count=0;
    for(unsigned i=0;i<SESSIONS;++i) {
        struct event_slot *ev=&events[i];
        if(!ev->used || ev->retired || !ev->in_flight || !ev->req_start_ms || now<ev->req_start_ms) continue;
        uint64_t age_ms=now-ev->req_start_ms;
        if(age_ms<CP_EVENTS_STALL_FIRST_MS) continue;
        /* A write can finish between the clock sample and trylock. Leave
         * the warning for the next poll so write_ms cannot exceed age_ms. */
        if(ev->write_done && now<ev->write_done_ms) continue;
        if(ev->stall_log_count>=CP_EVENTS_STALL_MAX_LOGS) continue;
        if(ev->stall_log_count>0 && ev->last_stall_log_ms && now>=ev->last_stall_log_ms &&
           now-ev->last_stall_log_ms<CP_EVENTS_STALL_REPEAT_MS) continue;
        int rx_pending=-1;
        if(ev->fd>2) {
            int avail=0;
            if(ioctl(ev->fd,FIONREAD,&avail)==0)rx_pending=avail;
        }
        ev->last_stall_log_ms=now;
        ev->stall_log_count++;
        snaps[count].fd=ev->fd;
        snaps[count].write_done=ev->write_done;
        snaps[count].rx_pending=rx_pending;
        snaps[count].seq=ev->seq;
        snaps[count].tx_eagain=ev->tx_eagain;
        snaps[count].rx_eagain=ev->rx_eagain;
        snaps[count].completed=ev->completed;
        snaps[count].age_ms=age_ms;
        snaps[count].write_ms=event_write_ms(ev);
        memcpy(snaps[count].kind,ev->kind,sizeof(snaps[count].kind));
        count++;
    }
    pthread_mutex_unlock(&event_lock);
    for(unsigned i=0;i<count;++i) {
        LOG_WARN(LOG_MODULE,
                 "events stall fd=%d seq=%u kind=%s age_ms=%llu write_done=%d write_ms=%llu rx_pending=%d tx_eagain=%u rx_eagain=%u completed=%u",
                 snaps[i].fd, snaps[i].seq, snaps[i].kind,
                 (unsigned long long)snaps[i].age_ms, snaps[i].write_done,
                 (unsigned long long)snaps[i].write_ms,
                 snaps[i].rx_pending, snaps[i].tx_eagain, snaps[i].rx_eagain,
                 snaps[i].completed);
    }
    (void)snaps;
}
int cp_media_events_take_recovery(void *session, uint64_t now_ms,
                                  struct cp_events_stall_info *out)
{
    if(out)memset(out,0,sizeof(*out));
    if(!session || !now_ms || !__atomic_load_n(&event_active_count,__ATOMIC_ACQUIRE))
        return 0;
    if(pthread_mutex_trylock(&event_lock)!=0)return 0;
    int triggered=0, shut_fd=-1;
    for(unsigned i=0;i<SESSIONS;++i) {
        struct event_slot *ev=&events[i];
        if(!ev->used || ev->retired || ev->recovery_fired || ev->session!=session) continue;
        if(!ev->in_flight || !ev->req_start_ms || now_ms<ev->req_start_ms) continue;
        uint64_t age_ms=now_ms-ev->req_start_ms;
        uint64_t write_ms=event_write_ms(ev);
        /* The poll may have sampled its clock before the final write. Never
         * charge local send backpressure against the phone's response time. */
        if(age_ms<write_ms || age_ms-write_ms<CP_EVENTS_RECOVERY_MS) continue;
        /* If the peer already replied and bytes are waiting unread in the kernel
         * RX buffer, this is a local main_queue reader delay, not a dead peer. */
        if(ev->write_done && ev->fd>2) {
            int unread=0;
            if(ioctl(ev->fd,FIONREAD,&unread)==0 && unread>0) continue;
        }
        ev->recovery_fired=1;
        /* Shut down atomically inside the same event_lock critical section so
         * the events-stall path has no second trylock window. */
        if(ev->fd>2 && !ev->shut_down) {
            ev->shut_down=1;
            (void)shutdown(ev->fd,SHUT_RDWR);
            shut_fd=ev->fd;
        }
        if(out) {
            out->fd=ev->fd;
            out->write_done=ev->write_done;
            out->seq=ev->seq;
            out->tx_eagain=ev->tx_eagain;
            out->rx_eagain=ev->rx_eagain;
            out->completed=ev->completed;
            out->age_ms=age_ms;
            out->write_ms=write_ms;
            memcpy(out->kind,ev->kind,sizeof(out->kind));
        }
        triggered=1;
        break;
    }
    pthread_mutex_unlock(&event_lock);
    if(shut_fd>2) {
        LOG_WARN(LOG_MODULE,"shut down wireless events socket fd=%d",shut_fd);
    }
    return triggered;
}
int cp_media_shutdown_events(void *session)
{
    int shut_fds[SESSIONS];
    unsigned i, count=0;
    if(!session || !__atomic_load_n(&event_active_count,__ATOMIC_ACQUIRE))return 0;
    /* Never block http_queue / wireless_hook.lock behind event_lock if Events
     * I/O is somehow stuck; return -1 so caller retries on the next 1 Hz tick. */
    if(pthread_mutex_trylock(&event_lock)!=0)return -1;
    for(i=0;i<SESSIONS;++i) {
        struct event_slot *ev=&events[i];
        if(ev->used && !ev->retired && ev->session==session && ev->fd>2 && !ev->shut_down) {
            ev->shut_down=1;
            /* Non-blocking kernel wakeup while event_lock pins ev->fd before
             * our close() hook releases/reuses the descriptor. */
            (void)shutdown(ev->fd,SHUT_RDWR);
            shut_fds[count++]=ev->fd;
        }
    }
    pthread_mutex_unlock(&event_lock);
    for(i=0;i<count;++i) {
        (void)shut_fds[i];
        LOG_WARN(LOG_MODULE,"shut down wireless events socket fd=%d",shut_fds[i]);
    }
    return (int)count;
}
/* HTTPClientInvalidate is asynchronous. Only the actual close relinquishes
 * the fd. Keep crypto attached until then, under the same lock as I/O, but
 * skip event_lock completely on the 99.99% of fds that are not event sockets. */
HOOK_EXPORT int close(int fd)
{
    pthread_once(&libc_once,resolve_libc);
    if(!libc.close_fn){errno=ENOSYS;return -1;}
    if(maybe_event_fd(fd)){
        unsigned i;
        int matched=-1;
        int result,saved;
        int log_inflight=0, log_summary=0, write_done=0;
        uint32_t seq=0, tx_eagain=0, rx_eagain=0, completed=0, max_rtt_ms=0;
        uint64_t age_ms=0;
        char kind[40]={0};
        pthread_mutex_lock(&event_lock);
        for(i=0;i<SESSIONS;++i)if(events[i].used && events[i].fd==fd){matched=(int)i;break;}
        if(matched<0) {
            pthread_mutex_unlock(&event_lock);
            return libc.close_fn(fd);
        }
        uint64_t enter_ms=media_now_ms();
        __atomic_store_n(&event_io_op,3,__ATOMIC_RELAXED);
        __atomic_store_n(&event_io_enter_ms,enter_ms,__ATOMIC_RELEASE);
        result=libc.close_fn(fd);saved=errno;
        uint64_t after_ms=media_now_ms();
        __atomic_store_n(&event_io_enter_ms,0,__ATOMIC_RELEASE);
        __atomic_store_n(&event_io_op,0,__ATOMIC_RELAXED);
        if(result==0 || saved==EBADF){
            struct event_slot *ev=&events[matched];
            if(ev->in_flight) {
                log_inflight=1;
                seq=ev->seq; write_done=ev->write_done;
                tx_eagain=ev->tx_eagain; rx_eagain=ev->rx_eagain;
                completed=ev->completed; max_rtt_ms=ev->max_rtt_ms;
                age_ms=(ev->req_start_ms && after_ms>=ev->req_start_ms)
                    ?after_ms-ev->req_start_ms:0;
                memcpy(kind,ev->kind,sizeof(kind));
            } else if(ev->completed>0 || ev->max_rtt_ms>=500u) {
                log_summary=1;
                completed=ev->completed; max_rtt_ms=ev->max_rtt_ms;
            }
            cp_pair_connection_free(ev->transport);memset(ev,0,sizeof(*ev));
            __atomic_store_n(&event_fds[matched],-1,__ATOMIC_RELEASE);
            if(__atomic_load_n(&event_active_count,__ATOMIC_RELAXED))
                __atomic_fetch_sub(&event_active_count,1u,__ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&event_lock);
        if(log_inflight) {
            LOG_WARN(LOG_MODULE,
                     "events closed with in-flight req fd=%d seq=%u kind=%s age_ms=%llu write_done=%d tx_eagain=%u rx_eagain=%u completed=%u max_rtt_ms=%u",
                     fd, seq, kind, (unsigned long long)age_ms, write_done,
                     tx_eagain, rx_eagain, completed, max_rtt_ms);
        } else if(log_summary) {
            LOG_INFO(LOG_MODULE,
                     "events closed fd=%d completed=%u max_rtt_ms=%u",
                     fd, completed, max_rtt_ms);
        }
        (void)write_done; (void)seq; (void)tx_eagain; (void)rx_eagain;
        (void)completed; (void)max_rtt_ms; (void)age_ms; (void)kind;
        errno=saved;return result;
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
