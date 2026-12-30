/* Lab video sink for altscreen_render on the MU1316 emulator.
 *
 * The production sink (altscreen_render/sink_omx_qnx.c) needs the Qualcomm OMX
 * decoder, EGLImage import and a DisplayManager-managed cluster window; the
 * guest has none of them. This sink is linked with the unchanged production
 * front end (main.c, frame_io.c, altctl.c), so the hook -> renderer wire on
 * 127.0.0.1:19831 is the real one. Each Annex-B payload goes to the second
 * stream of the in-QEMU H.264 device (hw/misc/mu1316/vdec.c, register bank 1 on
 * the virt-gpu media-control page), which writes RGBA straight into the
 * 1440x542 cluster plane. The host reads that plane (QMP pmemsave).
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "altscreen_render/sink.h"

#define GPU_MEDIA_CTRL     0x0bb00000u  /* +0x00 magic, +0x50.. AltScreen decode registers */
#define GPU_CLUSTER_PIXELS 0x0bc00000u  /* cluster plane: decoder output, RGBA8888 */
#define SCANOUT_MAGIC      0x57464434u
#define CLUSTER_W 1440
#define CLUSTER_H 542
#define INPUT_BYTES (1u << 20)

/* Word index on the control page: bank 1 starts at +0x50. */
enum { V_IN_PA = 0x50 / 4, V_IN_LEN, V_OUT_PA, V_OUT_W, V_OUT_H, V_CMD, V_STATUS, V_SRC_W, V_SRC_H };

static volatile uint32_t *vctrl;
static uint8_t *in_buf;
static uint64_t in_pa;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;   /* registers + state below */
static int ready;
static unsigned long session_frames, session_errors;

int av_sink_open(void)
{
    void *ctrl = mmap_device_memory(NULL, 4096, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, GPU_MEDIA_CTRL);
    void *in = mmap(NULL, INPUT_BYTES, PROT_READ | PROT_WRITE, MAP_PHYS | MAP_ANON, NOFD, 0);
    off64_t pa = 0;

    if (ctrl == MAP_FAILED || in == MAP_FAILED) {
        perror("altscreen_render[lab]: mapping the decoder");
        return -1;
    }
    if (*(volatile uint32_t *)ctrl != SCANOUT_MAGIC) {
        fprintf(stderr, "altscreen_render[lab]: no virt-gpu media-control page\n");
        return -1;
    }
    if (mem_offset64(in, NOFD, INPUT_BYTES, &pa, NULL) || pa >> 32) {
        perror("altscreen_render[lab]: input buffer address");
        return -1;
    }
    in_buf = in;
    in_pa = (uint64_t)pa;
    vctrl = ctrl;
    vctrl[V_CMD] = 2;
    fprintf(stderr, "altscreen_render[lab]: decoder stream 1 -> cluster plane %dx%d\n", CLUSTER_W, CLUSTER_H);
    return 0;
}

int av_sink_frame_ex(const uint8_t *annexb, uint32_t len, uint64_t received_ms,
                     const alt_frame_meta_t *meta)
{
    int status, first = 0;
    unsigned w = 0, h = 0;

    (void)received_ms;
    if (!vctrl || !annexb || !len || len > INPUT_BYTES) {
        return -1;
    }
    pthread_mutex_lock(&lock);
    memcpy(in_buf, annexb, len);
    vctrl[V_IN_PA] = (uint32_t)in_pa;
    vctrl[V_IN_LEN] = len;
    vctrl[V_OUT_PA] = GPU_CLUSTER_PIXELS;
    vctrl[V_OUT_W] = CLUSTER_W;
    vctrl[V_OUT_H] = CLUSTER_H;
    vctrl[V_CMD] = 1;               /* MMIO write is synchronous: decode completes here */
    status = (int)vctrl[V_STATUS];
    if (status == 1) {
        w = vctrl[V_SRC_W];
        h = vctrl[V_SRC_H];
        first = ++session_frames == 1;
        ready = 1;
    } else if (status == 2) {
        ++session_errors;
    }
    pthread_mutex_unlock(&lock);
    if (first) {
        printf("MHI2Q_ALT_FIRST_FRAME %ux%u\n", w, h);
        fflush(stdout);
    }
    /* A parameter-set message yields no picture; any other decode error loses
     * the reference chain, so drop the link and let the hook send a fresh IDR. */
    if (status == 2 && !(meta && (meta->flags & ALT_WIRE_CONFIG))) {
        fprintf(stderr, "altscreen_render[lab]: decode error on %u bytes\n", (unsigned)len);
        return -1;
    }
    return 0;
}

int av_sink_frame(const uint8_t *annexb, uint32_t len, uint64_t received_ms)
{
    return av_sink_frame_ex(annexb, len, received_ms, NULL);
}

int av_sink_video_ready(void)
{
    int r;

    pthread_mutex_lock(&lock);
    r = ready;
    pthread_mutex_unlock(&lock);
    return r;
}

int av_sink_loader_ready(void) { return 0; }
int av_sink_output_stalled(void) { return 0; }
void av_sink_present_snapshot(int *video_ready, int *loader_ready, int *output_stalled) {
    int r = av_sink_video_ready();
    if (video_ready) *video_ready = r;
    if (loader_ready) *loader_ready = 0;
    if (output_stalled) *output_stalled = 0;
}

void av_sink_set_layout(int mode, int style, int rawSkin)
{
    (void)mode; (void)style; (void)rawSkin;
}

void av_sink_session_end(void)
{
    unsigned long frames, errors;

    pthread_mutex_lock(&lock);
    frames = session_frames;
    errors = session_errors;
    session_frames = session_errors = 0;
    ready = 0;
    if (vctrl) {
        vctrl[V_CMD] = 2;
    }
    pthread_mutex_unlock(&lock);
    if (frames || errors) {
        printf("MHI2Q_ALT_SESSION_END frames=%lu errors=%lu\n", frames, errors);
        fflush(stdout);
    }
}

void av_sink_close(void)
{
    av_sink_session_end();
}

void av_sink_fatal_exit(int exit_code, const char *reason)
{
    fprintf(stderr, "altscreen_render[lab]: fatal exit %d: %s\n", exit_code, reason ? reason : "");
    _exit(exit_code);
}

const char *av_sink_omx_stage(void) { return NULL; }
