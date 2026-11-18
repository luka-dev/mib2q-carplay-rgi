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

struct VirtGpuState {
    SysBusDevice parent_obj;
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
