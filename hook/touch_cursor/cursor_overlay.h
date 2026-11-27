#ifndef CARPLAY_CURSOR_OVERLAY_H
#define CARPLAY_CURSOR_OVERLAY_H

#include "../framework/hook_framework.h"
#include <stdint.h>
#include <stdbool.h>

/* CMD_CURSOR_STATE flags bitmask */
#define CURSOR_FLAG_VISIBLE  0x01u
#define CURSOR_FLAG_PRESSED  0x02u
#define CURSOR_FLAG_MOVING   0x04u

/* Overlay sprite canvas dimensions (covers Siri chromatic trail + wake strands). */
#define CURSOR_CANVAS_W      128
#define CURSOR_CANVAS_H      128

/* Central MMI screen and the DisplayManager displayable the cursor is composited as.
 * Must match dc[78] = {16, 97, 59} in DisplayManagerMIB2High.defineContexts(). */
#define CURSOR_SCREEN_W        1024
#define CURSOR_SCREEN_H        480
#define CURSOR_DISPLAYABLE_ID  97

typedef struct {
    uint8_t  flags;
    uint16_t x;
    uint16_t y;
    uint8_t  alpha;
} cursor_state_t;

/* Apple-grade hollow circular Siri ring animation parameters:
 * - Idle: razor-sharp dual-tone hollow white ring + tight charcoal keyline (0% CPU).
 * - Wake: Variant 2 luminous glowing plasma strands converging cleanly into the ring (`wake_env`).
 * - Steady glide: ONE luminous feathered Siri peak rising outward along `+dir` (`bloom`).
 * - Vector turn: brief soft residual peak (`turn_bloom`) + smooth hue shift on >45 deg turns.
 * - Press / Drag: crisp 8% compression + frosted Liquid Glass hold fill (no rainbow noise). */
typedef struct {
    float   bloom;       /* 0.0 (idle) .. 1.0 (luminous outward Siri peak) */
    float   dir_x;       /* unit vector X of primary motion direction */
    float   dir_y;       /* unit vector Y of primary motion direction */
    float   phase;       /* continuous animation phase in radians */
    float   wake_env;    /* 0.0 .. 1.0 Variant 2 glowing multi-strand wake envelope */
    float   turn_bloom;  /* 0.0 .. 1.0 brief soft fading residual peak during turns */
    float   dir2_x;      /* unit vector X of previous direction during turn */
    float   dir2_y;      /* unit vector Y of previous direction during turn */
    uint8_t color_idx;   /* active Siri palette index (0..3) */
    uint8_t color2_idx;  /* previous Siri palette index during turn (0..3) */
    float   scale;       /* 0.0 (default -> 1.0) or animated radius multiplier (wake/release/fade) */
    float   press_t;     /* 0.0 (unpressed) .. 1.0 (pressed) smooth tactile transition */
} cursor_anim_t;

extern const hook_module_def_t cursor_overlay_module;

/* 1 Hz tick from bus timer thread: hides the overlay if Java goes silent and
 * probes DisplayManager adoption / disown of the managed window. */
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
