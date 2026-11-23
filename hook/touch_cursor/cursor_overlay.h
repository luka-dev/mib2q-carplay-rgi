#ifndef CARPLAY_CURSOR_OVERLAY_H
#define CARPLAY_CURSOR_OVERLAY_H

#include "../framework/hook_framework.h"
#include <stdint.h>
#include <stdbool.h>

/* CMD_CURSOR_STATE flags bitmask */
#define CURSOR_FLAG_VISIBLE  0x01u
#define CURSOR_FLAG_PRESSED  0x02u
#define CURSOR_FLAG_MOVING   0x04u
#define CURSOR_FLAG_MORPHED  0x08u

/* Overlay sprite canvas dimensions (covers Siri chromatic trail + morphed UI pills). */
#define CURSOR_CANVAS_W      224
#define CURSOR_CANVAS_H      144

typedef struct {
    uint8_t  flags;
    uint16_t x;
    uint16_t y;
    uint8_t  alpha;
    uint16_t morph_w;
    uint16_t morph_h;
} cursor_state_t;

/* Fluid circular Siri ring animation parameters:
 * - Idle: clean hollow white ring (0% CPU).
 * - Wake / Press: full multi-wave circular Siri burst (`burst` > 0).
 * - Steady glide: 1 calm chromatic Siri wave on the leading edge (`bloom`, `dir_x/y`, `color_idx`).
 * - Vector turn: a 2nd wave blooms/fades in a new Siri color (`turn_bloom`, `dir2_x/y`, `color2_idx`). */
typedef struct {
    float   bloom;       /* 0.0 (idle white ring) .. 1.0 (single leading Siri wave) */
    float   dir_x;       /* unit vector X of primary motion direction */
    float   dir_y;       /* unit vector Y of primary motion direction */
    float   phase;       /* continuous wave phase in radians */
    float   burst;       /* 0.0 .. 1.0 multi-wave circular Siri burst (wake-up & knob press) */
    float   turn_bloom;  /* 0.0 .. 1.0 secondary fading wave during direction change */
    float   dir2_x;      /* unit vector X of previous direction during turn */
    float   dir2_y;      /* unit vector Y of previous direction during turn */
    uint8_t color_idx;   /* active Siri palette index (0..3) */
    uint8_t color2_idx;  /* previous Siri palette index during turn (0..3) */
} cursor_anim_t;

extern const hook_module_def_t cursor_overlay_module;

/* 1 Hz watchdog tick from bus timer thread (hides overlay if Java goes silent). */
void cursor_overlay_tick(void);

/* Pure premultiplied RGBA8888 (byte0=R, byte1=G, byte2=B, byte3=A, matching MU1316
 * SCREEN_FORMAT_RGBA8888) SDF + Siri chromatic fluid bloom renderer.
 * Passing anim == NULL renders stationary state (bloom = 0). */
void cursor_overlay_render_rgba_anim(uint8_t *buf, int stride_bytes,
                                     int canvas_w, int canvas_h,
                                     const cursor_state_t *st,
                                     const cursor_anim_t *anim);

/* Convenience stationary entry point (anim == NULL). */
void cursor_overlay_render_rgba(uint8_t *buf, int stride_bytes,
                                int canvas_w, int canvas_h,
                                const cursor_state_t *st);

#endif /* CARPLAY_CURSOR_OVERLAY_H */
