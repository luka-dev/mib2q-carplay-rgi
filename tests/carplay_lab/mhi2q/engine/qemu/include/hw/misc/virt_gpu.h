/*
 * In-QEMU GPU passthrough device for the ARM 'virt' machine.
 *
 * Exposes an 8MB+ RAM region (the glpass SPSC shm_region) at a fixed phys base.
 * The guest's libGLESv2/libEGL shim maps it (GLPASS_SHM_PHYS=<base>) and writes
 * a GL command stream into the c2h ring exactly as before — but now the CONSUMER
 * is a render thread INSIDE qemu (ANGLE -> Metal), not the external glpass_serve
 * process. This eliminates the fixed guest-RAM SHM carve-out (frees that RAM for
 * procnto) and makes the GPU a real emulated device.
 */
#ifndef HW_MISC_VIRT_GPU_H
#define HW_MISC_VIRT_GPU_H

#include "hw/sysbus.h"
#include "chardev/char-fe.h"
#include "qemu/thread.h"

#define TYPE_VIRT_GPU "virt-gpu"

/*
 * The QOM cast macro is named VIRT_GPU_DEV (not VIRT_GPU) to avoid colliding
 * with the VIRT_GPU memmap enum entry in hw/arm/virt.h (same trick as the
 * virt-keypad device). OBJECT_DECLARE_SIMPLE_TYPE derives the type name from
 * the macro stem as TYPE_##stem, so alias it to our type string.
 */
#define TYPE_VIRT_GPU_DEV TYPE_VIRT_GPU
OBJECT_DECLARE_SIMPLE_TYPE(VirtGpuState, VIRT_GPU_DEV)

/* 9 MiB: the shm_region is 64B header + 2 x 4MiB rings = 8MiB+64; round up. */
#define VIRT_GPU_RAM_SIZE 0x00900000

/* On-screen console geometry — MUST match SERVE_W/SERVE_H in
 * host/glpass_gpu_device_gl.c (the offscreen FBO the renderer reads back). */
#define VIRT_GPU_W 1024
#define VIRT_GPU_H 480

/* AltScreen (cluster) plane at aperture +0xc00000: pixels, then a 16-byte
 * trailer {magic, frame counter, coded width, coded height} at +0x2ff000. */
#define VIRT_GPU_CLUSTER_W 1440
#define VIRT_GPU_CLUSTER_H 542
#define VIRT_GPU_CLUSTER_OFFSET 0x00c00000
#define VIRT_GPU_CLUSTER_SIZE 0x00300000
#define VIRT_GPU_CLUSTER_TRAILER 0x002ff000
#define VIRT_GPU_CLUSTER_MAGIC 0x434c5354
#define VIRT_GPU_APERTURE_SIZE 0x00f00000

/* Optional live host framebuffer mirror (MHI2Q_LIVE_SHM). */
#define VIRT_GPU_LIVE_MAGIC    0x4d484932u /* "MHI2" */
#define VIRT_GPU_LIVE_VERSION  1u
#define VIRT_GPU_LIVE_MAIN_OFF 0x00001000u
#define VIRT_GPU_LIVE_ALT_OFF  0x00200000u
#define VIRT_GPU_LIVE_SIZE     0x00500000u

/* Optional host->guest labctl byte FIFO and guest->host PCM audio tap
 * mapped on scanout_control (+0x100 and +0x200). */
#define VIRT_GPU_LABCTL_FIFO   1024u
#define VIRT_GPU_LABCTL_MAGIC  0x4c43544cu /* "LCTL" */
#define VIRT_GPU_AUDIO_MAGIC   0x4150434du /* "APCM" */
#define VIRT_GPU_AUDIO_IDLE    0x41504330u /* "APC0" */

struct VirtGpuState {
    SysBusDevice parent_obj;
    MemoryRegion aperture;
    MemoryRegion scanout_ram;
    MemoryRegion scanout_control;
    MemoryRegion cluster_ram;  /* AltScreen plane: 1440x542 RGBA + trailer */
    uint32_t *scanout_frame;
    bool scanout_active;
    uint32_t vdec[2][16]; /* media-control +0x10 (main) / +0x50 (AltScreen): lab H.264 decode registers */
    CharBackend labctl_chr;
    CharBackend audio_chr;
    QemuMutex   labctl_lock;
    uint8_t     labctl_fifo[VIRT_GPU_LABCTL_FIFO];
    uint32_t    labctl_head;
    uint32_t    labctl_tail;
    uint32_t    labctl_count;
    uint32_t    audio_regs[8];
    void       *live_shm;
    int         live_shm_fd;
    MemoryRegion ram;     /* the shm_region, mapped at the device phys base */
    void        *ram_ptr; /* host pointer to the same bytes the guest writes */
    QemuThread   thread;  /* render thread (drains c2h; Phase 2: ANGLE dispatch) */
    bool         running;

    /* On-screen mirror of the rendered FBO for -display cocoa. The render
     * thread fills 'fb' (xRGB8888, top-down) under fb_lock and schedules 'bh';
     * the BH and the console gfx_update callback (both run on the QEMU main
     * loop) blit 'fb' into the console's DisplaySurface. graphic_console is not
     * thread-safe, so the render thread never touches the surface directly. */
    QemuConsole *con;
    QEMUBH      *bh;
    QemuMutex    fb_lock;
    uint8_t     *fb;       /* VIRT_GPU_W*VIRT_GPU_H*4 */
    bool         fb_dirty;
};

#endif /* HW_MISC_VIRT_GPU_H */
