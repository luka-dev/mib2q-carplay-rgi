/* Explicit, finite paired PCM measurement. Usage in README.md. */
#include "pcm.h"
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
static volatile sig_atomic_t stop;
static void finish(int sig) { (void)sig; stop=1; }
static int drain(FILE *f, cabin_queue *q, unsigned index, uint32_t *count)
{
    uint32_t head=CABIN_READ(&q->head), tail=CABIN_READ(&q->tail);
    if (head-tail>CABIN_SLOTS) return -1;
    while (tail!=head) {
        cabin_slot *s=&q->slots[tail%CABIN_SLOTS];
        cabin_packet h=s->h;
        if (h.sequence!=tail || h.frames>CABIN_FRAMES || !h.channels ||
            h.channels>CABIN_CHANNELS || (h.track==CABIN_OUTPUT)!=index ||
            h.track<CABIN_BUFFERED || h.track>CABIN_OUTPUT) return -1;
        if (fwrite(&h,1,sizeof(h),f)!=sizeof(h) ||
            fwrite(s->data,1,cabin_bytes(&h),f)!=cabin_bytes(&h)) return -1;
        *count += h.frames;
        CABIN_SET(&q->tail,++tail);
    }
    return 0;
}
int main(int argc, char **argv)
{
    int fd, out, failed=1;
    uint32_t mode, duration, count[2]={0}, deadline;
    char *end;
    long seconds;
    FILE *file;
    cabin_link *link;
    struct timespec pause={0,5000000L};
    if (argc!=4 || (strcmp(argv[1],"buffered") && strcmp(argv[1],"realtime"))) {
        fprintf(stderr,"Usage: cabin-rec buffered|realtime seconds(2..45) new-file.cpab\n");
        return 2;
    }
    seconds=strtol(argv[2],&end,10);
    if (*end || seconds<2 || seconds>45) return 2;
    duration=(uint32_t)seconds*1000u;
    mode=!strcmp(argv[1],"buffered") ? CABIN_BUFFERED : CABIN_REALTIME;
    signal(SIGINT,finish);
    signal(SIGTERM,finish);
    fd=shm_open(CABIN_NAME,O_CREAT|O_EXCL|O_RDWR,0600);
    if (fd<0) { perror("cannot arm cabin measurement"); return 1; }
    if (ftruncate(fd,sizeof(cabin_link))) { perror("ftruncate"); goto cleanup; }
    link=mmap(NULL,sizeof(*link),PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
    if (link==MAP_FAILED) { perror("mmap"); goto cleanup; }
    memset(link,0,sizeof(*link));
    out=open(argv[3],O_CREAT|O_EXCL|O_WRONLY,0600);
    if (out<0) { perror("new file"); goto unmap; }
    file=fdopen(out,"wb");
    if (!file) { close(out); goto unmap; }
    if (fwrite("CPAB0001",1,8,file)!=8) goto close_file;
    link->mode=mode;
    deadline=link->deadline=cabin_now()+duration;
    printf("Recording test media for %ld s, Ctrl+C to stop.\n",seconds);
    fflush(stdout);
    CABIN_SET(&link->active,1u);
    failed=0;
    while (!stop && (int32_t)(deadline-cabin_now())>0) {
        if (drain(file,&link->q[0],0,&count[0]) || drain(file,&link->q[1],1,&count[1])) {
            failed=1; break;
        }
        nanosleep(&pause,NULL);
    }
    CABIN_SET(&link->active,0u);
    for (unsigned i=0;i<2;i++) {
        cabin_queue *q=&link->q[i];
        if (drain(file,q,i,&count[i]) || !count[i] || CABIN_READ(&q->lost)) failed=1;
        printf("%c frames=%u lost=%u\n",'A'+i,count[i],CABIN_READ(&q->lost));
    }
    if (link->q[0].pid!=link->q[1].pid) failed=1;
    if (!failed && fwrite("CPABDONE",1,8,file)!=8) failed=1;
close_file:
    if (fclose(file)) failed=1;
    if (failed) fprintf(stderr,"Invalid take. Check free space, diagnostic build and selected media path.\n");
unmap:
    munmap(link,sizeof(*link));
cleanup:
    close(fd);
    shm_unlink(CABIN_NAME);
    return failed;
}
