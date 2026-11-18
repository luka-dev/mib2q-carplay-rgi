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
#include "qemu/thread.h"
#include "qemu/main-loop.h"
#include "qapi/error.h"
#include "hw/sysbus.h"
#include "hw/misc/virt_gpu.h"
#include "ui/console.h"
#include "ui/surface.h"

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
               s->fb + (size_t)y * VIRT_GPU_W * 4, (size_t)VIRT_GPU_W * 4);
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
    s->fb_dirty = true;
    qemu_mutex_unlock(&s->fb_lock);
    qemu_bh_schedule(s->bh);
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
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->ram);

    /* On-screen output: register a graphic console so the rendered FBO shows in
     * the -display cocoa window. All console setup runs here on the main loop. */
    qemu_mutex_init(&s->fb_lock);
    s->fb = g_malloc0((size_t)VIRT_GPU_W * VIRT_GPU_H * 4);
    s->con = graphic_console_init(dev, 0, &virt_gpu_gfx_ops, s);
    qemu_console_resize(s->con, VIRT_GPU_W, VIRT_GPU_H);
    s->bh = qemu_bh_new(virt_gpu_bh, s);
    glpass_gpu_set_present(virt_gpu_present, s);

    s->running = true;
    qemu_thread_create(&s->thread, "virt-gpu-render",
                       virt_gpu_render, s, QEMU_THREAD_JOINABLE);
}

static void virt_gpu_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = virt_gpu_realize;
    dc->user_creatable = false;   /* the machine instantiates it */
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
