#ifndef CARPLAY_CURSOR_MAGNET_H
#define CARPLAY_CURSOR_MAGNET_H

#include "../framework/hook_framework.h"
#include <stdbool.h>
#include <stdint.h>

#define CURSOR_MAGNET_W           256
#define CURSOR_MAGNET_H           120
#define CURSOR_MAGNET_MAX_TARGETS 24

typedef struct {
    uint16_t cx;
    uint16_t cy;
    uint16_t hw;
    uint16_t hh;
} cursor_target_t;

extern const hook_module_def_t cursor_magnet_module;

/* Called by cursor_overlay whenever the cursor becomes visible/hidden so
 * CV scanning uses 0% CPU while the cursor is hidden. */
void cursor_magnet_set_active(bool visible);

/* Pure C UI-element detector on a 256x120 RGBA8888 (4 bytes/px) downscaled
 * capture of the 1024x480 CarPlay Main Screen.  Returns target count [0..max]. */
int cursor_magnet_detect_rgba256x120(const uint8_t *rgba, int stride_bytes,
                                     cursor_target_t *out, int max_targets);

/* Encode targets into EVT_CURSOR_TARGETS wire payload. Returns byte length. */
uint32_t cursor_magnet_encode(const cursor_target_t *targets, int count,
                              uint8_t *buf, uint32_t cap);

#endif /* CARPLAY_CURSOR_MAGNET_H */
