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

/* Overlay sprite canvas dimensions (covers circular cursor and morphed UI pills). */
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

extern const hook_module_def_t cursor_overlay_module;

/* 1 Hz watchdog tick from bus timer thread (hides overlay if Java goes silent). */
void cursor_overlay_tick(void);

/* Pure RGBA8888 premultiplied SDF renderer (also directly exercised by host tests). */
void cursor_overlay_render_rgba(uint8_t *buf, int stride_bytes,
                                int canvas_w, int canvas_h,
                                const cursor_state_t *st);

#endif /* CARPLAY_CURSOR_OVERLAY_H */
