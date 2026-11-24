#ifndef CARPLAY_CURSOR_MAGNET_H
#define CARPLAY_CURSOR_MAGNET_H

#include "../framework/hook_framework.h"
#include <stdbool.h>
#include <stdint.h>

/* Ultra-light 128x60 (8x downscale of 1024x480):
 *  - 7,680 pixels = 30 KB RGBA readback (4x less DRAM bandwidth than 256x120)
 *  - Working set (mag[7680] + vis_gen[7680] + stack) fits inside Cortex-A9 32 KB L1D
 *  - ARMv7 NEON processes 8 pixels/iter (~20-40 us per changed frame; ~0.2 us when static). */
#define CURSOR_MAGNET_W           128
#define CURSOR_MAGNET_H           60
#define CURSOR_MAGNET_MAX_TARGETS 24

typedef struct {
    uint16_t cx;
    uint16_t cy;
    uint16_t hw;
    uint16_t hh;
} cursor_target_t;

typedef struct {
    uint32_t last_hash;
    bool     has_hash;
    bool     pending_confirm;
    cursor_target_t prev[CURSOR_MAGNET_MAX_TARGETS];
    int      prev_count;
    bool     prev_valid;
    cursor_target_t stable[CURSOR_MAGNET_MAX_TARGETS];
    int      stable_count;
} cursor_magnet_state_t;

extern const hook_module_def_t cursor_magnet_module;

/* Called by cursor_overlay whenever cursor becomes visible/hidden (0% CPU when hidden). */
void cursor_magnet_set_active(bool visible);

/* Inform CV detector whether CarPlay Dock sits on the right (RHD) vs left (LHD). */
void cursor_magnet_set_rhd(bool rhd);

/* Register our own cursor overlay screen_window_t so screen_post_window() skips it. */
void cursor_magnet_ignore_window(void *win);

/* Fast 128x60 downsamplers for live QNX Screen CarPlay video buffers:
 *  - Qualcomm Adreno/Venus 64x32 macro-tiled NV12 (format 0x1000c; uv_plane optional).
 *  - Linear NV12 (SCREEN_FORMAT_NV12; uv_plane optional).
 *  - Linear RGBA8888 / RGBX8888 / BGRA8888 / BGRX8888. */
void cursor_magnet_detile_0x1000c_to_rgba128x60(const uint8_t *y_plane,
                                              const uint8_t *uv_plane,
                                              int w, int h,
                                              uint8_t *rgba_out);
void cursor_magnet_downsample_nv12_to_rgba128x60(const uint8_t *y_plane,
                                                const uint8_t *uv_plane,
                                                int stride, int w, int h,
                                                uint8_t *rgba_out);
void cursor_magnet_downsample_rgba_to_rgba128x60(const uint8_t *src,
                                                int stride, int w, int h,
                                                bool swap_rb,
                                                uint8_t *rgba_out);

/* 64-sample FNV-1a fingerprint over 128x60 RGBA (~150 CPU cycles). */
uint32_t cursor_magnet_fingerprint_128x60(const uint8_t *rgba, int stride_bytes);

/* Pure C / ARMv7 NEON UI-element detector on a 128x60 RGBA8888 capture of 1024x480.
 * Filters out diagonal map roads/clutter via axis-aligned bounding-box border alignment.
 * Returns target count [0..max_targets]. */
int cursor_magnet_detect_rgba128x60(const uint8_t *rgba, int stride_bytes,
                                    cursor_target_t *out, int max_targets);
int cursor_magnet_detect_rgba128x60_ex(const uint8_t *rgba, int stride_bytes,
                                       bool dock_right,
                                       cursor_target_t *out, int max_targets);

/* Stateful update with early-exit fingerprint + 2-frame temporal stability filter
 * (moving map geometry is rejected; static UI buttons on moving maps lock cleanly).
 * Returns true if `out_targets` changed and should be published on CarplayBus. */
bool cursor_magnet_process_frame(cursor_magnet_state_t *st,
                                 const uint8_t *rgba, int stride_bytes,
                                 cursor_target_t *out_targets, int *out_count);
bool cursor_magnet_process_frame_ex(cursor_magnet_state_t *st,
                                    const uint8_t *rgba, int stride_bytes,
                                    bool dock_right,
                                    cursor_target_t *out_targets, int *out_count);

/* Encode targets into EVT_CURSOR_TARGETS wire payload. Returns byte length. */
uint32_t cursor_magnet_encode(const cursor_target_t *targets, int count,
                              uint8_t *buf, uint32_t cap);

#endif /* CARPLAY_CURSOR_MAGNET_H */
