/*
 * In-QEMU GPU passthrough device for the ARM 'virt' machine — Phase 1.
 *
 * Phase 1 (this file): expose the glpass shm_region as a RAM BAR and run a
 * render thread that performs the host handshake and DRAINS the c2h GL command
 * ring (parsing [u16 op][u32 len][payload] frames) so the guest never blocks.
 * No GL dispatch yet — Phase 2 links ANGLE and replays the stream.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 or later.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/bswap.h"
#include "qemu/thread.h"
#include "qemu/main-loop.h"
#include "qapi/error.h"
#include "hw/sysbus.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "hw/misc/virt_gpu.h"
#include "ui/console.h"
#include "ui/surface.h"
#include "exec/cpu-common.h"
#include <sys/mman.h>
#include <fcntl.h>

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t main_seq;
    uint32_t main_w;
    uint32_t main_h;
    uint32_t scanout_active;
    uint32_t alt_seq;
    uint32_t alt_w;
    uint32_t alt_h;
    uint32_t alt_coded_w;
    uint32_t alt_coded_h;
    uint32_t _pad[5];
} VirtGpuLiveHeader;

static void live_shm_init(VirtGpuState *s)
{
    const char *path = getenv("MHI2Q_LIVE_SHM");
    s->live_shm = NULL;
    s->live_shm_fd = -1;
    if (!path || !path[0]) {
        return;
    }
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        fprintf(stderr, "[virt-gpu] failed to open MHI2Q_LIVE_SHM=%s: %s\n", path, strerror(errno));
        return;
    }
    if (ftruncate(fd, VIRT_GPU_LIVE_SIZE) != 0) {
        fprintf(stderr, "[virt-gpu] failed to size MHI2Q_LIVE_SHM=%s: %s\n", path, strerror(errno));
        close(fd);
        return;
    }
    void *ptr = mmap(NULL, VIRT_GPU_LIVE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        fprintf(stderr, "[virt-gpu] failed to mmap MHI2Q_LIVE_SHM=%s: %s\n", path, strerror(errno));
        close(fd);
        return;
    }
    memset(ptr, 0, sizeof(VirtGpuLiveHeader));
    VirtGpuLiveHeader *hdr = (VirtGpuLiveHeader *)ptr;
    hdr->version = VIRT_GPU_LIVE_VERSION;
    hdr->main_w = VIRT_GPU_W;
    hdr->main_h = VIRT_GPU_H;
    hdr->alt_w = VIRT_GPU_CLUSTER_W;
    hdr->alt_h = VIRT_GPU_CLUSTER_H;
    __atomic_store_n(&hdr->magic, VIRT_GPU_LIVE_MAGIC, __ATOMIC_RELEASE);
    s->live_shm = ptr;
    s->live_shm_fd = fd;
    fprintf(stderr, "[virt-gpu] live framebuffer mirror active: %s\n", path);
}

static void live_shm_publish_main_locked(VirtGpuState *s)
{
    if (!s->live_shm) {
        return;
    }
    VirtGpuLiveHeader *hdr = (VirtGpuLiveHeader *)s->live_shm;
    const void *src = s->scanout_active ? (const void *)s->scanout_frame : (const void *)s->fb;
    if (!src) {
        return;
    }
    memcpy((uint8_t *)s->live_shm + VIRT_GPU_LIVE_MAIN_OFF, src, (size_t)VIRT_GPU_W * VIRT_GPU_H * 4);
    hdr->scanout_active = s->scanout_active ? 1u : 0u;
    __atomic_add_fetch(&hdr->main_seq, 1u, __ATOMIC_RELEASE);
}

static void live_shm_publish_alt(VirtGpuState *s, const uint8_t *rgba, int coded_w, int coded_h)
{
    if (!s->live_shm || !rgba) {
        return;
    }
    VirtGpuLiveHeader *hdr = (VirtGpuLiveHeader *)s->live_shm;
    memcpy((uint8_t *)s->live_shm + VIRT_GPU_LIVE_ALT_OFF, rgba,
           (size_t)VIRT_GPU_CLUSTER_W * VIRT_GPU_CLUSTER_H * 4);
    hdr->alt_coded_w = (uint32_t)coded_w;
    hdr->alt_coded_h = (uint32_t)coded_h;
    __atomic_add_fetch(&hdr->alt_seq, 1u, __ATOMIC_RELEASE);
}

/* Mirror of guest/host shm.h — the SPSC region the guest shim writes. Keep in
 * lockstep with that header. */
#define SHM_MAGIC    0x47534852u   /* "GSHR" */
#define SHM_VERSION  1u
#define SHM_RING     (1u << 22)    /* 4 MiB per direction (power of two) */

typedef struct {
    volatile uint32_t magic, version;
    volatile uint32_t host_ready, guest_ready;
    volatile uint32_t c2h_head, c2h_tail;   /* guest writes head, host writes tail */
    volatile uint32_t h2c_head, h2c_tail;
    uint32_t _pad[8];
    uint8_t  c2h[SHM_RING];
    uint8_t  h2c[SHM_RING];
} shm_region;

/* Provided by host/glpass_gpu_device_gl.c (archived into libglpassrender_gl.a):
 * inits an offscreen CGL/OpenGL context (the complete backend_gl renderer) and
 * runs glp_serve_shm over the region. (The ANGLE/Metal variant — glpass_gpu_render
 * in glpass_gpu_device.c — is kept in git for the future Metal path.) */
extern int glpass_gpu_render_gl(void *shm);

/* Present hook: the renderer calls this (on the render thread) once per
 * eglSwapBuffers with the freshly read-back RGB frame. See glpass_gpu_set_present
 * in host/glpass_gpu_device_gl.c. */
extern void glpass_gpu_set_present(
    void (*cb)(void *u, const unsigned char *rgb, int w, int h), void *u);

/*
 * On-screen presentation.
 *
 * Threading: the renderer runs on virt_gpu's own pthread (virt_gpu_render), NOT
 * a QEMU thread, and reads pixels with glReadPixels — all host-side. QEMU's
 * graphic_console / DisplaySurface API must only be touched from the main loop.
 * So virt_gpu_present (render thread) only converts pixels into the device-owned
 * 'fb' staging buffer under fb_lock and kicks a bottom-half. virt_gpu_bh and the
 * console gfx_update callback both run on the main loop and do the surface blit.
 */

/* MAIN LOOP ONLY. Caller must hold fb_lock. Copies staging fb into the console
 * surface. Returns true if a repaint should follow. */
static bool virt_gpu_blit_locked(VirtGpuState *s)
{
    DisplaySurface *surface;
    if (!s->fb_dirty || !s->con) {
        return false;
    }
    surface = qemu_console_surface(s->con);
    if (!surface ||
        surface_width(surface) != VIRT_GPU_W ||
        surface_height(surface) != VIRT_GPU_H) {
        return false;
    }
    /* surface is PIXMAN_x8r8g8b8, stride may exceed w*4 — copy row by row. */
    for (int y = 0; y < VIRT_GPU_H; y++) {
        memcpy((uint8_t *)surface_data(surface) + (size_t)y * surface_stride(surface),
               (s->scanout_active ? (uint8_t *)s->scanout_frame : s->fb)
                   + (size_t)y * VIRT_GPU_W * 4, (size_t)VIRT_GPU_W * 4);
    }
    s->fb_dirty = false;
    return true;
}

/* Bottom-half scheduled by virt_gpu_present: runs on the main loop. */
static void virt_gpu_bh(void *opaque)
{
    VirtGpuState *s = opaque;
    bool painted;
    qemu_mutex_lock(&s->fb_lock);
    painted = virt_gpu_blit_locked(s);
    qemu_mutex_unlock(&s->fb_lock);
    if (painted) {
        dpy_gfx_update_full(s->con);
    }
}

/* Console refresh tick (main loop): repaint from the latest staging frame even
 * if the BH coalesced, and on first display / window re-expose. */
static void virt_gpu_gfx_update(void *opaque)
{
    virt_gpu_bh(opaque);
}

static void virt_gpu_invalidate(void *opaque)
{
    VirtGpuState *s = opaque;
    dpy_gfx_update_full(s->con);
}

static const GraphicHwOps virt_gpu_gfx_ops = {
    .invalidate = virt_gpu_invalidate,
    .gfx_update = virt_gpu_gfx_update,
};

/* RENDER THREAD. rgb is W*H*3, bottom-up (GL origin); pack into top-down
 * xRGB8888 staging, then wake the main loop. */
static void virt_gpu_present(void *u, const unsigned char *rgb, int w, int h)
{
    VirtGpuState *s = u;
    if (w != VIRT_GPU_W || h != VIRT_GPU_H || !s->fb) {
        return;
    }
    qemu_mutex_lock(&s->fb_lock);
    for (int y = 0; y < h; y++) {
        const unsigned char *src = rgb + (size_t)(h - 1 - y) * w * 3; /* flip */
        uint32_t *dst = (uint32_t *)(s->fb + (size_t)y * w * 4);
        for (int x = 0; x < w; x++) {
            dst[x] = 0xff000000u | ((uint32_t)src[0] << 16) |
                     ((uint32_t)src[1] << 8) | (uint32_t)src[2];
            src += 3;
        }
    }
    bool visible = !s->scanout_active;
    s->fb_dirty |= visible;
    if (visible) {
        live_shm_publish_main_locked(s);
    }
    qemu_mutex_unlock(&s->fb_lock);
    if (visible) {
        qemu_bh_schedule(s->bh);
    }
}

static void *virt_gpu_render(void *opaque)
{
    VirtGpuState *s = opaque;
    shm_region *r = (shm_region *)s->ram_ptr;

    /* Wait for the guest shim to publish the ring (it stores magic LAST). */
    while (s->running && (r->magic != SHM_MAGIC || r->version != SHM_VERSION)) {
        g_usleep(200000);
    }
    if (!s->running) {
        return NULL;
    }
    fprintf(stderr, "[virt-gpu] guest SHM ring up (magic=GSHR); starting ANGLE renderer\n");
    /*
     * Hand the region to the in-qemu ANGLE renderer. glpass_gpu_render() calls
     * glp_angle_init() then glp_serve_shm(), which sets host_ready and runs the
     * GL command consumer (rendering to an offscreen Metal pbuffer, dumping PPM
     * frames) until the guest closes the channel.
     */
    glpass_gpu_render_gl(s->ram_ptr);
    return NULL;
}

/* WFD port 4 publishes a complete RGBA8888 frame, then rings the
 * doorbell. Keep a snapshot until the next commit or media-plane removal. */
#define SCANOUT_MAGIC 0x57464434  /* WFD4 */
#define SCANOUT_BYTES (VIRT_GPU_W * VIRT_GPU_H * 4)

/* Lab H.264 decode on the same control page (mu1316/vdec.c). Two register
 * banks, one per guest process so their writes never interleave: +0x10 is the
 * main screen (dio_manager's OMX stand-in), +0x50 is AltScreen (the lab
 * altscreen_render sink). Word registers in a bank: 0 input PA, 1 input bytes,
 * 2 output PA, 3 output width, 4 output height, 5 command (1 decode, 2 reset),
 * 6 status (1 frame written, 0 more data needed, 2 error), 7/8 coded size.
 * The output is packed R,G,B,A rows, the layout of the media plane above. */
#define VDEC_BANK_BASE 0x10
#define VDEC_BANK_SIZE 0x40
#define VDEC_BANKS_END (VDEC_BANK_BASE + 2 * VDEC_BANK_SIZE)
extern int mu1316_vdec_decode(int stream, const uint8_t *in, int len, uint8_t *out, int out_w,
                              int out_h, int *src_w, int *src_h);
extern void mu1316_vdec_reset(int stream);

static void vdec_command(VirtGpuState *s, unsigned bank, uint32_t command)
{
    uint32_t *r = s->vdec[bank];
    int w = 0, h = 0, done;

    r[6] = 2;
    if (command == 2) {
        mu1316_vdec_reset(bank);
        r[6] = 0;
        return;
    }
    if (command != 1 || !r[1] || r[1] > (4u << 20) || !r[3] || !r[4] || r[3] > 4096 || r[4] > 4096) {
        return;
    }
    g_autofree uint8_t *in = g_malloc(r[1]);
    g_autofree uint8_t *out = g_malloc((size_t)r[3] * r[4] * 4);
    cpu_physical_memory_read(r[0], in, r[1]);
    done = mu1316_vdec_decode(bank, in, r[1], out, r[3], r[4], &w, &h);
    if (done > 0) {
        cpu_physical_memory_write(r[2], out, (size_t)r[3] * r[4] * 4);
        r[7] = w;
        r[8] = h;
        if (bank == 1) {
            /* Same MMIO write as the pixels: a host read never sees one without the other. */
            uint32_t *trailer = (uint32_t *)((uint8_t *)memory_region_get_ram_ptr(&s->cluster_ram)
                                             + VIRT_GPU_CLUSTER_TRAILER);
            trailer[0] = cpu_to_le32(VIRT_GPU_CLUSTER_MAGIC);
            trailer[1] = cpu_to_le32(le32_to_cpu(trailer[1]) + 1);
            trailer[2] = cpu_to_le32(w);
            trailer[3] = cpu_to_le32(h);
            memory_region_set_dirty(&s->cluster_ram, VIRT_GPU_CLUSTER_TRAILER, 16);
            if (r[3] == VIRT_GPU_CLUSTER_W && r[4] == VIRT_GPU_CLUSTER_H) {
                live_shm_publish_alt(s, out, w, h);
            }
        }
    }
    r[6] = done < 0 ? 2 : done;
}

static int labctl_can_receive(void *opaque)
{
    VirtGpuState *s = opaque;
    qemu_mutex_lock(&s->labctl_lock);
    int avail = (int)(VIRT_GPU_LABCTL_FIFO - s->labctl_count);
    qemu_mutex_unlock(&s->labctl_lock);
    return avail;
}

static void labctl_receive(void *opaque, const uint8_t *buf, int size)
{
    VirtGpuState *s = opaque;
    qemu_mutex_lock(&s->labctl_lock);
    for (int i = 0; i < size && s->labctl_count < VIRT_GPU_LABCTL_FIFO; i++) {
        s->labctl_fifo[s->labctl_tail] = buf[i];
        s->labctl_tail = (s->labctl_tail + 1u) % VIRT_GPU_LABCTL_FIFO;
        s->labctl_count++;
    }
    qemu_mutex_unlock(&s->labctl_lock);
}

static void audio_emit_pcm(VirtGpuState *s)
{
    uint32_t pa = s->audio_regs[0];
    uint32_t len = s->audio_regs[1];
    uint32_t rate = s->audio_regs[2];
    uint32_t fmt = s->audio_regs[3];
    if (!qemu_chr_fe_backend_connected(&s->audio_chr)) {
        return;
    }
    if (!len || len > 65536u || !rate) {
        return;
    }
    g_autofree uint8_t *buf = g_malloc(16u + len);
    uint16_t channels = (uint16_t)(fmt & 0xffffu);
    uint16_t bits = (uint16_t)((fmt >> 16) & 0xffffu);
    stl_le_p(buf + 0, VIRT_GPU_AUDIO_MAGIC);
    stl_le_p(buf + 4, rate);
    stw_le_p(buf + 8, channels);
    stw_le_p(buf + 10, bits ? bits : 16u);
    stl_le_p(buf + 12, len);
    cpu_physical_memory_read(pa, buf + 16, len);
    qemu_chr_fe_write_all(&s->audio_chr, buf, (int)(16u + len));
}

static uint64_t scanout_read(void *opaque, hwaddr addr, unsigned size)
{
    VirtGpuState *s = opaque;
    if (addr >= VDEC_BANK_BASE && addr < VDEC_BANKS_END) {
        hwaddr reg = addr - VDEC_BANK_BASE;
        return s->vdec[reg / VDEC_BANK_SIZE][reg % VDEC_BANK_SIZE / 4];
    }
    if (addr == 0x100) {
        qemu_mutex_lock(&s->labctl_lock);
        uint32_t count = s->labctl_count;
        qemu_mutex_unlock(&s->labctl_lock);
        return (count > 0 ? 1u : 0u) | (count << 16);
    }
    if (addr == 0x104) {
        uint32_t val = 0;
        bool popped = false;
        qemu_mutex_lock(&s->labctl_lock);
        if (s->labctl_count > 0) {
            val = s->labctl_fifo[s->labctl_head];
            s->labctl_head = (s->labctl_head + 1u) % VIRT_GPU_LABCTL_FIFO;
            s->labctl_count--;
            popped = true;
        }
        qemu_mutex_unlock(&s->labctl_lock);
        if (popped && qemu_chr_fe_backend_connected(&s->labctl_chr)) {
            qemu_chr_fe_accept_input(&s->labctl_chr);
        }
        return val;
    }
    if (addr == 0x108) {
        return VIRT_GPU_LABCTL_MAGIC;
    }
    if (addr >= 0x200 && addr < 0x220) {
        unsigned idx = (addr - 0x200) / 4;
        if (idx == 5) {
            return qemu_chr_fe_backend_connected(&s->audio_chr)
                       ? VIRT_GPU_AUDIO_MAGIC : VIRT_GPU_AUDIO_IDLE;
        }
        return s->audio_regs[idx];
    }
    return addr == 0 ? SCANOUT_MAGIC : 0;
}

static void scanout_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    VirtGpuState *s = opaque;
    if (addr >= VDEC_BANK_BASE && addr < VDEC_BANKS_END) {
        hwaddr reg = addr - VDEC_BANK_BASE;
        unsigned bank = reg / VDEC_BANK_SIZE, index = reg % VDEC_BANK_SIZE / 4;
        s->vdec[bank][index] = value;
        if (index == 5) {
            vdec_command(s, bank, value);
        }
        return;
    }
    if (addr >= 0x200 && addr < 0x220) {
        unsigned idx = (addr - 0x200) / 4;
        s->audio_regs[idx] = (uint32_t)value;
        if (idx == 4 && value == 1) {
            audio_emit_pcm(s);
        }
        return;
    }
    if (addr != 4 || value > 1) {
        return;
    }
    qemu_mutex_lock(&s->fb_lock);
    if (value) {
        const uint8_t *p = memory_region_get_ram_ptr(&s->scanout_ram);
        for (size_t i = 0; i < VIRT_GPU_W * VIRT_GPU_H; ++i, p += 4) {
            s->scanout_frame[i] = 0xff000000u | ((uint32_t)p[0] << 16)
                                 | ((uint32_t)p[1] << 8) | p[2];
        }
    }
    s->scanout_active = value != 0;
    s->fb_dirty = true;
    live_shm_publish_main_locked(s);
    qemu_mutex_unlock(&s->fb_lock);
    qemu_bh_schedule(s->bh);
}

static const MemoryRegionOps scanout_ops = {
    .read = scanout_read,
    .write = scanout_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void virt_gpu_reset(DeviceState *dev)
{
    scanout_write(VIRT_GPU_DEV(dev), 4, 0, 4);
}

static void virt_gpu_realize(DeviceState *dev, Error **errp)
{
    VirtGpuState *s = VIRT_GPU_DEV(dev);
    Error *err = NULL;

    memory_region_init_ram(&s->ram, OBJECT(s), "virt-gpu-ram",
                           VIRT_GPU_RAM_SIZE, &err);
    if (err) {
        error_propagate(errp, err);
        return;
    }
    s->ram_ptr = memory_region_get_ram_ptr(&s->ram);
    memset(s->ram_ptr, 0, VIRT_GPU_RAM_SIZE);
    memory_region_init_ram(&s->scanout_ram, OBJECT(s), "virt-gpu-media",
                           SCANOUT_BYTES, &err);
    if (err) {
        error_propagate(errp, err);
        return;
    }
    memory_region_init_io(&s->scanout_control, OBJECT(s), &scanout_ops, s,
                          "virt-gpu-media-control", 0x1000);
    memory_region_init_ram(&s->cluster_ram, OBJECT(s), "virt-gpu-cluster",
                           VIRT_GPU_CLUSTER_SIZE, &err);
    if (err) {
        error_propagate(errp, err);
        return;
    }
    memset(memory_region_get_ram_ptr(&s->cluster_ram), 0, VIRT_GPU_CLUSTER_SIZE);
    memory_region_init(&s->aperture, OBJECT(s), "virt-gpu", VIRT_GPU_APERTURE_SIZE);
    memory_region_add_subregion(&s->aperture, 0, &s->ram);
    memory_region_add_subregion(&s->aperture, 0x900000, &s->scanout_ram);
    memory_region_add_subregion(&s->aperture, 0xb00000, &s->scanout_control);
    memory_region_add_subregion(&s->aperture, VIRT_GPU_CLUSTER_OFFSET, &s->cluster_ram);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->aperture);
    s->scanout_frame = g_malloc0(SCANOUT_BYTES);

    /* On-screen output: register a graphic console so the rendered FBO shows in
     * the -display cocoa window. All console setup runs here on the main loop. */
    qemu_mutex_init(&s->fb_lock);
    qemu_mutex_init(&s->labctl_lock);
    qemu_chr_fe_set_handlers(&s->labctl_chr, labctl_can_receive, labctl_receive,
                             NULL, NULL, s, NULL, true);
    live_shm_init(s);
    s->fb = g_malloc0((size_t)VIRT_GPU_W * VIRT_GPU_H * 4);
    s->con = graphic_console_init(dev, 0, &virt_gpu_gfx_ops, s);
    qemu_console_resize(s->con, VIRT_GPU_W, VIRT_GPU_H);
    s->bh = qemu_bh_new(virt_gpu_bh, s);
    glpass_gpu_set_present(virt_gpu_present, s);

    s->running = true;
    qemu_thread_create(&s->thread, "virt-gpu-render",
                       virt_gpu_render, s, QEMU_THREAD_JOINABLE);
}

static Property virt_gpu_properties[] = {
    DEFINE_PROP_CHR("labctl", VirtGpuState, labctl_chr),
    DEFINE_PROP_CHR("audio", VirtGpuState, audio_chr),
    DEFINE_PROP_END_OF_LIST(),
};

static void virt_gpu_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = virt_gpu_realize;
    dc->reset = virt_gpu_reset;
    dc->user_creatable = false;   /* the machine instantiates it */
    device_class_set_props(dc, virt_gpu_properties);
}

static const TypeInfo virt_gpu_info = {
    .name          = TYPE_VIRT_GPU,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(VirtGpuState),
    .class_init    = virt_gpu_class_init,
};

static void virt_gpu_register_types(void)
{
    type_register_static(&virt_gpu_info);
}

type_init(virt_gpu_register_types)
