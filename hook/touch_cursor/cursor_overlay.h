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

/* Fluid Siri motion-bloom & wake-ripple animation parameters. */
typedef struct {
    float bloom;   /* 0.0 (stationary white circle) .. 1.0 (full Siri wave stretched in pull dir) */
    float dir_x;   /* unit vector X of pull/motion direction */
    float dir_y;   /* unit vector Y of pull/motion direction */
    float phase;   /* continuous wave phase in radians */
    float wake;    /* 0.0 (inactive) .. 1.0 (expanding concentric Siri wake-up ripples) */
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
