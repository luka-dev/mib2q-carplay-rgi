/*
 * Native QNX Screen 60 Hz hardware-composited cursor overlay for MU1316.
 *
 * Eliminates Java/EAL Kanzi scene redraw latency (fireRenderEvent on -Xint J9)
 * by owning a small 224x144 RGBA8888 C2D-composited window on Display 4
 * (1024x480 @ 60 Hz).
 *
 * Fast path (normal pointer movement): only SCREEN_PROPERTY_POSITION +
 * screen_flush_context() (~0.3 ms C2D hardware move, zero pixel redraw).
 * Shape redraw path (press / moving / iPadOS rounded-rect morph): anti-aliased
 * SDF premultiplied RGBA8888 sprite posted via screen_post_window().
 *
 * libscreen.so.1 is opened via dlopen() so libcarplay_hook.so acquires zero
 * hard DT_NEEDED dependencies; if Screen is unavailable, EVT_CURSOR_READY=0
 * tells Java CursorPad to fall back seamlessly to EAL CarPlayCursorRing.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
#include "cursor_overlay.h"
#include "cursor_magnet.h"
#include "../framework/bus.h"
#include "../framework/bus_protocol.h"
#include "../framework/logging.h"

#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef __QNX__
#include <screen/screen.h>
#else
typedef void *screen_context_t;
typedef void *screen_window_t;
typedef void *screen_buffer_t;
typedef void *screen_display_t;
#define SCREEN_APPLICATION_CONTEXT      0
#define SCREEN_FORMAT_RGBA8888          8
#define SCREEN_USAGE_WRITE              (1 << 2)
#define SCREEN_PRE_MULTIPLIED_ALPHA     1
#define SCREEN_TRANSPARENCY_SOURCE_OVER 3
#define SCREEN_PROPERTY_ALPHA_MODE      1
#define SCREEN_PROPERTY_BUFFER_SIZE     5
#define SCREEN_PROPERTY_DISPLAY         11
#define SCREEN_PROPERTY_FORMAT          14
#define SCREEN_PROPERTY_GLOBAL_ALPHA    16
#define SCREEN_PROPERTY_POINTER         34
#define SCREEN_PROPERTY_POSITION        35
#define SCREEN_PROPERTY_RENDER_BUFFERS  37
#define SCREEN_PROPERTY_SIZE            40
#define SCREEN_PROPERTY_STRIDE          44
#define SCREEN_PROPERTY_TRANSPARENCY    46
#define SCREEN_PROPERTY_USAGE           48
#define SCREEN_PROPERTY_VISIBLE         51
#define SCREEN_PROPERTY_ZORDER          54
#define SCREEN_PROPERTY_DISPLAY_COUNT   59
#define SCREEN_PROPERTY_DISPLAYS        60
#define SCREEN_PROPERTY_ID              87
#endif

DEFINE_LOG_MODULE(CURSOR_OVL);

#define CURSOR_DISPLAY_ID     4
#define CURSOR_ZORDER         90
#define CURSOR_WATCHDOG_MS    4000u

/* ============================================================
 * Pure SDF anti-aliased Apple iPadOS translucent cursor renderer
 * Premultiplied RGBA8888 (little-endian: byte0=R, byte1=G, byte2=B, byte3=A
 * or Screen RGBA8888 0xAARRGGBB? Wait: display_check.c verified MU1316
 * SCREEN_FORMAT_RGBA8888 little-endian uint32_t = 0xAARRGGBB -> B,G,R,A bytes,
 * and for monochrome white/grey/black R==G==B so byte order is invariant!).
 * ============================================================ */
static inline float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float smoothstepf(float edge0, float edge1, float x) {
    float t = clampf((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

/* Signed distance to rounded box centered at origin with half-extents (bx, by)
 * and corner radius r. Negative inside, 0 on boundary, positive outside. */
static inline float sd_round_box(float px, float py, float bx, float by, float r) {
    float qx = fabsf(px) - (bx - r);
    float qy = fabsf(py) - (by - r);
    float ox = qx > 0.0f ? qx : 0.0f;
    float oy = qy > 0.0f ? qy : 0.0f;
    float outside = sqrtf(ox * ox + oy * oy);
    float inside = fminf(fmaxf(qx, qy), 0.0f);
    return outside + inside - r;
}

void cursor_overlay_render_rgba(uint8_t *buf, int stride_bytes,
                                int canvas_w, int canvas_h,
                                const cursor_state_t *st) {
    if (!buf || stride_bytes < canvas_w * 4 || canvas_w <= 0 || canvas_h <= 0 || !st) return;

    const bool pressed = (st->flags & CURSOR_FLAG_PRESSED) != 0;
    const bool moving  = (st->flags & CURSOR_FLAG_MOVING) != 0;
    const bool morphed = (st->flags & CURSOR_FLAG_MORPHED) != 0
                         && st->morph_w >= 32 && st->morph_h >= 32;

    float bx, by, cr;
    if (morphed) {
        float w = (float)st->morph_w;
        float h = (float)st->morph_h;
        if (w > (float)(canvas_w - 16)) w = (float)(canvas_w - 16);
        if (h > (float)(canvas_h - 16)) h = (float)(canvas_h - 16);
        if (pressed) { w *= 0.94f; h *= 0.94f; }
        bx = w * 0.5f;
        by = h * 0.5f;
        cr = fminf(16.0f, fminf(bx, by) * 0.55f);
    } else {
        float r = moving ? 24.0f : 18.0f;
        if (pressed) r *= 0.80f;
        bx = r;
        by = r;
        cr = r;
    }

    const float cx = (float)canvas_w * 0.5f;
    const float cy = (float)canvas_h * 0.5f;
    const float fill_alpha   = morphed ? (pressed ? 0.28f : 0.18f) : (pressed ? 0.50f : 0.34f);
    const float rim_width    = morphed ? 2.4f : 2.6f;
    const float rim_alpha    = pressed ? 0.96f : 0.90f;
    const float shadow_alpha = 0.42f;
    const float shadow_spread = 4.5f;

    /* Tight bounding box around the shape to keep ARMv7 render < 0.25 ms. */
    memset(buf, 0, (size_t)stride_bytes * (size_t)canvas_h);
    int x0 = (int)floorf(cx - bx - shadow_spread - 2.0f);
    int x1 = (int)ceilf(cx + bx + shadow_spread + 2.0f);
    int y0 = (int)floorf(cy - by - shadow_spread - 2.0f);
    int y1 = (int)ceilf(cy + by + shadow_spread + 2.0f);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= canvas_w) x1 = canvas_w - 1;
    if (y1 >= canvas_h) y1 = canvas_h - 1;

    for (int py = y0; py <= y1; py++) {
        uint32_t *row = (uint32_t *)(buf + py * stride_bytes);
        float dy = ((float)py + 0.5f) - cy;
        for (int px = x0; px <= x1; px++) {
            float dx = ((float)px + 0.5f) - cx;
            float d = sd_round_box(dx, dy, bx, by, cr);

            /* Outer soft drop shadow for legibility on white Apple Maps & dark UI. */
            float sa = 0.0f;
            if (d > -1.0f && d < shadow_spread) {
                float s = 1.0f - smoothstepf(0.0f, shadow_spread, d);
                sa = shadow_alpha * s * s;
            }

            /* Interior frosted white fill. */
            float inside = 1.0f - smoothstepf(-0.75f, 0.75f, d);
            float fa = inside * fill_alpha;

            /* Crisp bright white rim along boundary [-rim_width .. 0]. */
            float rim_outer = 1.0f - smoothstepf(-0.75f, 0.75f, d);
            float rim_inner = smoothstepf(-rim_width - 0.75f, -rim_width + 0.75f, d);
            float ra = rim_outer * rim_inner * rim_alpha;

            /* Subtle crisp center precision dot (only in circular mode). */
            float da = 0.0f;
            if (!morphed) {
                float cd = sqrtf(dx * dx + dy * dy) - (pressed ? 3.2f : 2.5f);
                da = (1.0f - smoothstepf(-0.7f, 0.7f, cd)) * (pressed ? 0.92f : 0.72f);
            }

            /* Composite white layers (fill + rim + dot) over dark shadow (premultiplied). */
            float white_a = fmaxf(fmaxf(fa, ra), da);
            float out_a = white_a + sa * (1.0f - white_a);
            if (out_a <= 0.002f) continue;

            /* White RGB is 1.0, shadow RGB is 0.0 -> premultiplied RGB = white_a. */
            uint32_t a8 = (uint32_t)(clampf(out_a, 0.0f, 1.0f) * 255.0f + 0.5f);
            uint32_t c8 = (uint32_t)(clampf(white_a, 0.0f, 1.0f) * 255.0f + 0.5f);
            /* Monochrome premultiplied: R==G==B==c8, A==a8 (matches both RGBA & BGRA). */
            row[px] = (a8 << 24) | (c8 << 16) | (c8 << 8) | c8;
        }
    }
}

/* ============================================================
 * Screen backend seam (real libscreen.so.1 on QNX, mockable in host tests)
 * ============================================================ */
typedef struct {
    int (*create_context)(screen_context_t *, int);
    int (*destroy_context)(screen_context_t);
    int (*get_context_property_iv)(screen_context_t, int, int *);
    int (*get_context_property_pv)(screen_context_t, int, void **);
    int (*get_display_property_iv)(screen_display_t, int, int *);
    int (*create_window)(screen_window_t *, screen_context_t);
    int (*destroy_window)(screen_window_t);
    int (*set_window_property_iv)(screen_window_t, int, const int *);
    int (*set_window_property_pv)(screen_window_t, int, void **);
    int (*get_window_property_pv)(screen_window_t, int, void **);
    int (*create_window_buffers)(screen_window_t, int);
    int (*get_buffer_property_pv)(screen_buffer_t, int, void **);
    int (*get_buffer_property_iv)(screen_buffer_t, int, int *);
    int (*post_window)(screen_window_t, screen_buffer_t, int, const int *, int);
    int (*flush_context)(screen_context_t, int);
} screen_api_t;

static screen_api_t     g_scr;
static void            *g_scr_lib = NULL;
static screen_context_t g_ctx = NULL;
static screen_window_t  g_win = NULL;

static pthread_mutex_t  g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t   g_cond = PTHREAD_COND_INITIALIZER;
static pthread_t        g_tid;
static bool             g_thread_created = false;
static bool             g_stop = false;
static bool             g_ready = false;

static cursor_state_t   g_pending;
static uint32_t         g_pending_gen = 0;
static uint64_t         g_last_cmd_ms = 0;

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static bool shape_differs(const cursor_state_t *a, const cursor_state_t *b, bool valid) {
    if (!valid) return true;
    const uint8_t mask = CURSOR_FLAG_PRESSED | CURSOR_FLAG_MOVING | CURSOR_FLAG_MORPHED;
    if ((a->flags & mask) != (b->flags & mask)) return true;
    if ((a->flags & CURSOR_FLAG_MORPHED) && (a->morph_w != b->morph_w || a->morph_h != b->morph_h))
        return true;
    return false;
}

static void publish_ready(bool is_ready) {
    uint8_t p[1] = { is_ready ? 1u : 0u };
    bus_send(EVT_CURSOR_READY, BUS_FLAG_BINARY | BUS_FLAG_STICKY, p, sizeof(p));
}

static bool resolve_screen_api(void) {
#ifdef CURSOR_OVERLAY_TESTING
    return g_scr.create_context != NULL;
#else
    g_scr_lib = dlopen("libscreen.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!g_scr_lib) g_scr_lib = dlopen("/proc/boot/libscreen.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!g_scr_lib) return false;
#define LOAD_SYM(field, name) do {                                  \
        void *sym = dlsym(g_scr_lib, name);                         \
        if (!sym) { dlclose(g_scr_lib); g_scr_lib = NULL; return false; } \
        memcpy(&g_scr.field, &sym, sizeof(sym));                    \
    } while (0)
    LOAD_SYM(create_context,          "screen_create_context");
    LOAD_SYM(destroy_context,         "screen_destroy_context");
    LOAD_SYM(get_context_property_iv, "screen_get_context_property_iv");
    LOAD_SYM(get_context_property_pv, "screen_get_context_property_pv");
    LOAD_SYM(get_display_property_iv, "screen_get_display_property_iv");
    LOAD_SYM(create_window,           "screen_create_window");
    LOAD_SYM(destroy_window,          "screen_destroy_window");
    LOAD_SYM(set_window_property_iv,  "screen_set_window_property_iv");
    LOAD_SYM(set_window_property_pv,  "screen_set_window_property_pv");
    LOAD_SYM(get_window_property_pv,  "screen_get_window_property_pv");
    LOAD_SYM(create_window_buffers,   "screen_create_window_buffers");
    LOAD_SYM(get_buffer_property_pv,  "screen_get_buffer_property_pv");
    LOAD_SYM(get_buffer_property_iv,  "screen_get_buffer_property_iv");
    LOAD_SYM(post_window,             "screen_post_window");
    LOAD_SYM(flush_context,           "screen_flush_context");
#undef LOAD_SYM
    return true;
#endif
}

static bool open_screen_window(void) {
    if (g_scr.create_context(&g_ctx, SCREEN_APPLICATION_CONTEXT) != 0 || !g_ctx) {
        g_ctx = NULL;
        return false;
    }

    int count = 0;
    if (g_scr.get_context_property_iv(g_ctx, SCREEN_PROPERTY_DISPLAY_COUNT, &count) != 0
            || count <= 0 || count > 8) {
        goto fail;
    }

    screen_display_t displays[8];
    memset(displays, 0, sizeof(displays));
    if (g_scr.get_context_property_pv(g_ctx, SCREEN_PROPERTY_DISPLAYS, (void **)displays) != 0)
        goto fail;

    int chosen = 0;
    for (int i = 0; i < count; i++) {
        int id = -1;
        if (g_scr.get_display_property_iv(displays[i], SCREEN_PROPERTY_ID, &id) == 0
                && id == CURSOR_DISPLAY_ID) {
            chosen = i;
            break;
        }
    }

    if (g_scr.create_window(&g_win, g_ctx) != 0 || !g_win) {
        g_win = NULL;
        goto fail;
    }

    int size[2] = { CURSOR_CANVAS_W, CURSOR_CANVAS_H };
    int pos[2]  = { 512 - CURSOR_CANVAS_W / 2, 240 - CURSOR_CANVAS_H / 2 };
    int fmt     = SCREEN_FORMAT_RGBA8888;
    int usage   = SCREEN_USAGE_WRITE;
    int alpha_m = SCREEN_PRE_MULTIPLIED_ALPHA;
    int transp  = SCREEN_TRANSPARENCY_SOURCE_OVER;
    int zorder  = CURSOR_ZORDER;
    int galpha  = 255;
    int visible = 0;

    if (g_scr.set_window_property_pv(g_win, SCREEN_PROPERTY_DISPLAY, (void **)&displays[chosen]) != 0) goto fail;
    if (g_scr.set_window_property_iv(g_win, SCREEN_PROPERTY_FORMAT, &fmt) != 0) goto fail;
    if (g_scr.set_window_property_iv(g_win, SCREEN_PROPERTY_USAGE, &usage) != 0) goto fail;
    if (g_scr.set_window_property_iv(g_win, SCREEN_PROPERTY_BUFFER_SIZE, size) != 0) goto fail;
    if (g_scr.set_window_property_iv(g_win, SCREEN_PROPERTY_SIZE, size) != 0) goto fail;
    if (g_scr.set_window_property_iv(g_win, SCREEN_PROPERTY_POSITION, pos) != 0) goto fail;
    if (g_scr.set_window_property_iv(g_win, SCREEN_PROPERTY_ZORDER, &zorder) != 0) goto fail;
    if (g_scr.set_window_property_iv(g_win, SCREEN_PROPERTY_GLOBAL_ALPHA, &galpha) != 0) goto fail;
    (void)g_scr.set_window_property_iv(g_win, SCREEN_PROPERTY_ALPHA_MODE, &alpha_m);
    (void)g_scr.set_window_property_iv(g_win, SCREEN_PROPERTY_TRANSPARENCY, &transp);
    if (g_scr.set_window_property_iv(g_win, SCREEN_PROPERTY_VISIBLE, &visible) != 0) goto fail;
    if (g_scr.create_window_buffers(g_win, 2) != 0) goto fail;
    (void)g_scr.flush_context(g_ctx, 0);
    return true;

fail:
    if (g_win) { g_scr.destroy_window(g_win); g_win = NULL; }
    if (g_ctx) { g_scr.destroy_context(g_ctx); g_ctx = NULL; }
    return false;
}

static void apply_state(const cursor_state_t *st,
                        cursor_state_t *last, bool *have_last,
                        bool *last_visible, int *last_pos, int *last_alpha) {
    bool want_vis = (st->flags & CURSOR_FLAG_VISIBLE) != 0 && st->alpha > 0;
#ifndef CURSOR_OVERLAY_TESTING
    if (want_vis != *last_visible) cursor_magnet_set_active(want_vis);
#endif
    if (!want_vis) {
        if (*last_visible) {
            int vis = 0;
            g_scr.set_window_property_iv(g_win, SCREEN_PROPERTY_VISIBLE, &vis);
            g_scr.flush_context(g_ctx, 0);
            *last_visible = false;
        }
        return;
    }

    bool posted = false;
    if (shape_differs(st, last, *have_last)) {
        screen_buffer_t buffers[2] = { NULL, NULL };
        uint8_t *pixels = NULL;
        int stride = 0;
        if (g_scr.get_window_property_pv(g_win, SCREEN_PROPERTY_RENDER_BUFFERS, (void **)buffers) == 0
                && buffers[0] != NULL
                && g_scr.get_buffer_property_pv(buffers[0], SCREEN_PROPERTY_POINTER, (void **)&pixels) == 0
                && pixels != NULL
                && g_scr.get_buffer_property_iv(buffers[0], SCREEN_PROPERTY_STRIDE, &stride) == 0
                && stride >= CURSOR_CANVAS_W * 4) {
            cursor_overlay_render_rgba(pixels, stride, CURSOR_CANVAS_W, CURSOR_CANVAS_H, st);
            int dirty[4] = { 0, 0, CURSOR_CANVAS_W, CURSOR_CANVAS_H };
            g_scr.post_window(g_win, buffers[0], 1, dirty, 0);
            *last = *st;
            *have_last = true;
            posted = true;
        }
    }

    int pos[2] = {
        (int)st->x - CURSOR_CANVAS_W / 2,
        (int)st->y - CURSOR_CANVAS_H / 2
    };
    bool need_flush = posted;
    if (!*last_visible || pos[0] != last_pos[0] || pos[1] != last_pos[1]) {
        g_scr.set_window_property_iv(g_win, SCREEN_PROPERTY_POSITION, pos);
        last_pos[0] = pos[0];
        last_pos[1] = pos[1];
        need_flush = true;
    }
    int alpha = (int)st->alpha;
    if (!*last_visible || alpha != *last_alpha) {
        g_scr.set_window_property_iv(g_win, SCREEN_PROPERTY_GLOBAL_ALPHA, &alpha);
        *last_alpha = alpha;
        need_flush = true;
    }
    if (!*last_visible) {
        int vis = 1;
        g_scr.set_window_property_iv(g_win, SCREEN_PROPERTY_VISIBLE, &vis);
        *last_visible = true;
        need_flush = true;
    }
    if (need_flush) {
        g_scr.flush_context(g_ctx, 0);
    }
}

static void *overlay_thread(void *arg) {
    (void)arg;
    cursor_state_t last;
    memset(&last, 0, sizeof(last));
    bool have_last = false;
    bool last_visible = false;
    int  last_pos[2] = { -9999, -9999 };
    int  last_alpha = -1;
    uint32_t seen_gen = 0;

    for (;;) {
        cursor_state_t st;
        pthread_mutex_lock(&g_lock);
        while (!g_stop && g_pending_gen == seen_gen) {
            pthread_cond_wait(&g_cond, &g_lock);
        }
        if (g_stop) {
            pthread_mutex_unlock(&g_lock);
            break;
        }
        st = g_pending;
        seen_gen = g_pending_gen;
        pthread_mutex_unlock(&g_lock);

        apply_state(&st, &last, &have_last, &last_visible, last_pos, &last_alpha);
    }

    if (last_visible && g_win && g_ctx) {
        int vis = 0;
        g_scr.set_window_property_iv(g_win, SCREEN_PROPERTY_VISIBLE, &vis);
        g_scr.flush_context(g_ctx, 0);
    }
    return NULL;
}

static uint16_t read_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void on_cursor_state(uint16_t type, uint8_t flags,
                            const uint8_t *p, uint32_t len, void *ctx) {
    (void)type; (void)ctx;
    if ((flags & BUS_FLAG_BINARY) == 0 || !p || len != 10u) return;

    uint16_t x = read_le16(p + 1);
    uint16_t y = read_le16(p + 3);
    if (x >= 1024u) x = 1023u;
    if (y >= 480u)  y = 479u;

    pthread_mutex_lock(&g_lock);
    if (g_ready) {
        g_pending.flags   = p[0];
        g_pending.x       = x;
        g_pending.y       = y;
        g_pending.alpha   = p[5];
        g_pending.morph_w = read_le16(p + 6);
        g_pending.morph_h = read_le16(p + 8);
        g_pending_gen++;
        g_last_cmd_ms = now_ms();
        pthread_cond_signal(&g_cond);
    }
    pthread_mutex_unlock(&g_lock);
}

void cursor_overlay_tick(void) {
    pthread_mutex_lock(&g_lock);
    if (g_ready && (g_pending.flags & CURSOR_FLAG_VISIBLE) != 0) {
        uint64_t now = now_ms();
        if (now >= g_last_cmd_ms && (now - g_last_cmd_ms) > CURSOR_WATCHDOG_MS) {
            g_pending.flags = 0;
            g_pending.alpha = 0;
            g_pending_gen++;
            pthread_cond_signal(&g_cond);
        }
    }
    pthread_mutex_unlock(&g_lock);
}

static void overlay_init(void) {
    bus_set_sticky(EVT_CURSOR_READY, true);
    bus_on(CMD_CURSOR_STATE, on_cursor_state, NULL);

    pthread_mutex_lock(&g_lock);
    g_stop = false;
    g_pending_gen = 0;
    memset(&g_pending, 0, sizeof(g_pending));
    g_ready = false;

    if (resolve_screen_api() && open_screen_window()) {
        if (pthread_create(&g_tid, NULL, overlay_thread, NULL) == 0) {
            g_thread_created = true;
            g_ready = true;
            LOG_INFO(LOG_MODULE, "native QNX Screen cursor overlay ready (%dx%d display=%d z=%d)",
                     CURSOR_CANVAS_W, CURSOR_CANVAS_H, CURSOR_DISPLAY_ID, CURSOR_ZORDER);
        } else {
            g_scr.destroy_window(g_win); g_win = NULL;
            g_scr.destroy_context(g_ctx); g_ctx = NULL;
        }
    } else {
        LOG_WARN(LOG_MODULE, "native QNX Screen cursor unavailable; Java EAL fallback active");
    }
    bool ready = g_ready;
    pthread_mutex_unlock(&g_lock);

    publish_ready(ready);
}

static void overlay_shutdown(void) {
    bus_off(CMD_CURSOR_STATE);

    pthread_mutex_lock(&g_lock);
    bool join = g_thread_created;
    g_stop = true;
    g_ready = false;
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_lock);

    if (join) {
        pthread_join(g_tid, NULL);
    }

    pthread_mutex_lock(&g_lock);
    g_thread_created = false;
    if (g_win) { g_scr.destroy_window(g_win); g_win = NULL; }
    if (g_ctx) { g_scr.destroy_context(g_ctx); g_ctx = NULL; }
    if (g_scr_lib) { dlclose(g_scr_lib); g_scr_lib = NULL; }
    pthread_mutex_unlock(&g_lock);
}

const hook_module_def_t cursor_overlay_module = {
    .name = "cursor-overlay",
    .priority = HOOK_PRIORITY_LOW,
    .on_init = overlay_init,
    .on_shutdown = overlay_shutdown,
};
