/* Opt-in measurement of local media PCM. Same-user, short-lived shared
 * memory only. The recorder, never the media thread, writes the file. */
#ifndef CABIN_PCM_H
#define CABIN_PCM_H
#include <stdint.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <errno.h>

#ifndef CABIN_NAME
#define CABIN_NAME "/carplay-cabin-measure-v1"
#endif
#define CABIN_SLOTS 128u
#define CABIN_FRAMES 512u
#define CABIN_CHANNELS 8u
#define CABIN_READ(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define CABIN_SET(p,v) __atomic_store_n((p),(v),__ATOMIC_RELEASE)
enum { CABIN_BUFFERED=1, CABIN_REALTIME=2, CABIN_OUTPUT=3 };
enum { CABIN_GAP=1, CABIN_SHORT=2, CABIN_AUX=4, CABIN_UNKNOWN=8 };
typedef struct {
    uint32_t track, channels, rate, frames, ms, sequence, flags, format;
} cabin_packet;
typedef struct {
    cabin_packet h;
    unsigned char data[CABIN_FRAMES * CABIN_CHANNELS * sizeof(float)];
} cabin_slot;
typedef struct {
    uint32_t head, tail, lost, pid;
    cabin_slot slots[CABIN_SLOTS];
} cabin_queue;
typedef struct {
    uint32_t active, mode, deadline;
    cabin_queue q[2];
} cabin_link;
typedef char cabin_header_size[sizeof(cabin_packet)==32 ? 1 : -1];
static uint32_t cabin_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)t.tv_sec * 1000u + (uint32_t)t.tv_nsec / 1000000u;
}
static size_t cabin_bytes(const cabin_packet *h)
{
    return h->frames * h->channels * (h->track == CABIN_REALTIME ? sizeof(int16_t) : sizeof(float));
}
#ifdef CARPLAY_CABIN_LAB
/* Each producer owns a separate attachment. Decoder calls are serialized
 * by render.lock, both output paths and realtime input by ioLock. */
typedef struct { cabin_link *map; uint32_t retry; } cabin_attachment;
static cabin_link *cabin_attach(unsigned track, uint32_t now)
{
    static cabin_attachment links[3];
    cabin_attachment *a = &links[track-1];
    struct stat st;
    int fd;
    void *ptr;
    if (a->map) {
        if (CABIN_READ(&a->map->active) && (int32_t)(a->map->deadline-now)>0)
            return a->map;
        munmap(a->map, sizeof(cabin_link));
        a->map = NULL;
    }
    if (a->retry && (int32_t)(a->retry-now)>0) return NULL;
    a->retry = now + 250u;
    fd = shm_open(CABIN_NAME, O_RDWR, 0);
    if (fd < 0) return NULL;
    if (fstat(fd,&st) || st.st_size != (off_t)sizeof(cabin_link) || st.st_uid != geteuid()) {
        close(fd);
        return NULL;
    }
    ptr = mmap(NULL,sizeof(cabin_link),PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
    close(fd);
    if (ptr == MAP_FAILED) return NULL;
    a->map = (cabin_link *)ptr;
    if (!CABIN_READ(&a->map->active) || (int32_t)(a->map->deadline-now)<=0) return NULL;
    return a->map;
}
static void cabin_publish(unsigned track, const void *pcm, size_t frames, unsigned channels,
                          unsigned rate, unsigned flags, unsigned format)
{
    uint32_t now = cabin_now(), pid, expected=0;
    const unsigned char *src = (const unsigned char *)pcm;
    cabin_link *link = cabin_attach(track, now);
    cabin_queue *q;
    if (!link || (track != CABIN_OUTPUT && track != link->mode)) return;
    if (track == CABIN_OUTPUT && format != link->mode) {
        flags |= CABIN_AUX;
        frames = 0;
    }
    q = &link->q[track==CABIN_OUTPUT];
    pid = (uint32_t)getpid();
    if (!__atomic_compare_exchange_n(&q->pid,&expected,pid,0,__ATOMIC_RELAXED,__ATOMIC_RELAXED)
        && expected != pid) {
        __atomic_fetch_add(&q->lost,1u,__ATOMIC_RELAXED);
        return;
    }
    if (!channels || channels>CABIN_CHANNELS || !src) {
        __atomic_fetch_add(&q->lost,1u,__ATOMIC_RELAXED);
        return;
    }
    do {
        uint32_t n = frames > CABIN_FRAMES ? CABIN_FRAMES : (uint32_t)frames;
        uint32_t head = CABIN_READ(&q->head);
        cabin_slot *s = &q->slots[head % CABIN_SLOTS];
        if (head-CABIN_READ(&q->tail) >= CABIN_SLOTS) {
            __atomic_fetch_add(&q->lost,1u,__ATOMIC_RELAXED);
            return;
        }
        s->h = (cabin_packet){track,channels,rate,n,now,head,flags,format};
        memcpy(s->data,src,cabin_bytes(&s->h));
        CABIN_SET(&q->head, head+1);
        src += n * channels * (track==CABIN_REALTIME ? sizeof(int16_t) : sizeof(float));
        frames -= n;
    } while (frames);
}
static void cabin_push(unsigned track, const void *pcm, size_t frames, unsigned channels,
                       unsigned rate, unsigned flags, unsigned format)
{
    int saved = errno;
    cabin_publish(track,pcm,frames,channels,rate,flags,format);
    errno = saved;
}
static void cabin_accepted(const void *pcm, ssize_t written, size_t offered,
                           unsigned channels, unsigned flags, unsigned route)
{
    size_t width = channels * sizeof(int32_t);
    size_t accepted = written>0 && width ? (size_t)written / width : 0;
    if (accepted > offered) accepted=offered;
    if (written<=0 || (size_t)written!=offered*width) flags |= CABIN_SHORT;
    cabin_push(CABIN_OUTPUT,pcm,accepted,channels,48000,flags,route);
}
#endif
#endif
