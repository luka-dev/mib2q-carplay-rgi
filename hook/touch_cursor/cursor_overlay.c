/*
 * Native QNX Screen 60 Hz hardware-composited cursor overlay for MU1316
 * with Apple Siri chromatic liquid-wave motion bloom.
 *
 * - Stationary / aiming: crisp translucent Apple circular pointer with subtle
 *   iridescent halo and dark drop shadow (readable on both white Maps & dark UI).
 * - Moving: smoothly blooms along the velocity vector into 3 additive-blended
 *   Siri chromatic waves (emerald/cyan, rose crimson, electric violet/cobalt)
 *   overlapping to a glowing pure-white core, plus a crisp white click anchor.
 * - Settling: 60 Hz spring-decay animates the bloom smoothly back to the compact
 *   circle over ~200 ms after motion stops, then sleeps on pthread_cond_wait
 *   with 0% CPU.
 * - Pressed: crisp 0.80x luminous pulse; Morphed: rounded-rect iPadOS halo with
 *   subtle chromatic shimmer around magnetized buttons.
 *
 * Byte order verified against MU1316 display_check.c / display_check.py:
 * SCREEN_FORMAT_RGBA8888 little-endian uint32 = (A<<24) | (B<<16) | (G<<8) | R.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
#include "cursor_overlay.h"
#include "cursor_magnet.h"
#include "../framework/bus.h"
#include "../framework/bus_protocol.h"
#include "../framework/logging.h"

#include <dlfcn.h>
#include <errno.h>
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
#define CURSOR_ANIM_DT_MS     16u    /* ~60 Hz bloom spring settle */

/* ============================================================
 * Fast math helpers (zero expf/sinf inside the per-pixel loop!)
 * ============================================================ */
static inline float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float smoothstepf(float edge0, float edge1, float x) {
    float t = clampf((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

/* Smooth concave-tapered Siri bell curve in [0..1]: (1 - t^2)^3 for |t| < 1, else 0. */
static inline float bellf(float t) {
    float t2 = t * t;
    if (t2 >= 1.0f) return 0.0f;
    float s = 1.0f - t2;
    return s * s * s;
}

static inline float sd_round_box(float px, float py, float bx, float by, float r) {
    float qx = fabsf(px) - (bx - r);
    float qy = fabsf(py) - (by - r);
    float ox = qx > 0.0f ? qx : 0.0f;
    float oy = qy > 0.0f ? qy : 0.0f;
    float outside = sqrtf(ox * ox + oy * oy);
    float inside = fminf(fmaxf(qx, qy), 0.0f);
    return outside + inside - r;
}

/* Pack premultiplied RGBA into MU1316 SCREEN_FORMAT_RGBA8888 (byte0=R,1=G,2=B,3=A). */
static inline uint32_t pack_premul_rgba(float r, float g, float b, float a) {
    a = clampf(a, 0.0f, 1.0f);
    uint32_t a8 = (uint32_t)(a * 255.0f + 0.5f);
    uint32_t r8 = (uint32_t)(clampf(r, 0.0f, a) * 255.0f + 0.5f);
    uint32_t g8 = (uint32_t)(clampf(g, 0.0f, a) * 255.0f + 0.5f);
    uint32_t b8 = (uint32_t)(clampf(b, 0.0f, a) * 255.0f + 0.5f);
    return (a8 << 24) | (b8 << 16) | (g8 << 8) | r8;
}

void cursor_overlay_render_rgba_anim(uint8_t *buf, int stride_bytes,
                                     int canvas_w, int canvas_h,
                                     const cursor_state_t *st,
                                     const cursor_anim_t *anim) {
    if (!buf || stride_bytes < canvas_w * 4 || canvas_w <= 0 || canvas_h <= 0 || !st) return;

    const bool pressed = (st->flags & CURSOR_FLAG_PRESSED) != 0;
    const bool moving  = (st->flags & CURSOR_FLAG_MOVING) != 0;
    const bool morphed = (st->flags & CURSOR_FLAG_MORPHED) != 0
                         && st->morph_w >= 32 && st->morph_h >= 32;

    const float bloom = (anim && !pressed && !morphed) ? clampf(anim->bloom, 0.0f, 1.0f) : 0.0f;
    float dir_x = (anim && (anim->dir_x != 0.0f || anim->dir_y != 0.0f)) ? anim->dir_x : 1.0f;
    float dir_y = (anim && (anim->dir_x != 0.0f || anim->dir_y != 0.0f)) ? anim->dir_y : 0.0f;
    const float phase = anim ? anim->phase : 0.0f;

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
        float r = moving ? 23.0f : 18.0f;
        if (pressed) r *= 0.80f;
        bx = r;
        by = r;
        cr = r;
    }

    const float cx = (float)canvas_w * 0.5f;
    const float cy = (float)canvas_h * 0.5f;
    /* Smoothly dissolve the stationary ring into the liquid Siri waveform during fast motion. */
    const float ring_vis      = morphed ? 1.0f : (1.0f - 0.84f * smoothstepf(0.12f, 0.88f, bloom));
    const float fill_alpha    = morphed ? (pressed ? 0.28f : 0.18f)
                                        : (pressed ? 0.52f : (0.34f * ring_vis));
    const float rim_width     = morphed ? 2.4f : 2.5f;
    const float rim_alpha     = pressed ? 0.96f : (0.90f * ring_vis);
    const float shadow_alpha  = 0.42f * (morphed ? 1.0f : (0.35f + 0.65f * ring_vis));
    const float shadow_spread = 4.5f;

    /* Precompute Siri chromatic wave lobe geometry ONCE per frame (zero trig in pixel loop).
     * 3 staggered chromatic waves mirroring classic Siri:
     *   Lobe 0 (leading):  Emerald Mint + Cyan inner edge
     *   Lobe 1 (middle):   Rose Crimson (overlaps Lobe 0 -> luminous white diamond)
     *   Lobe 2 (trailing): Deep Cobalt Blue (overlaps Lobe 1 -> electric lilac-violet) */
    const bool has_siri = (bloom > 0.015f);
    const float tail_len = 28.0f + 78.0f * bloom;   /* up to ~106 px fluid Siri wave */
    const float inv_l0 = 1.0f / (0.58f * tail_len);
    const float inv_l1 = 1.0f / (0.48f * tail_len);
    const float inv_l2 = 1.0f / (0.54f * tail_len);
    const float inv_spine = 1.0f / (0.76f * tail_len);
    const float u0 = -0.04f * tail_len + 4.0f * sinf(phase);
    const float u1 = -0.24f * tail_len + 3.5f * cosf(phase * 1.19f + 0.85f);
    const float u2 = -0.42f * tail_len + 4.5f * sinf(phase * 0.87f + 2.05f);
    const float u_spine = -0.22f * tail_len;
    const float amp0 = (7.5f + 19.5f * bloom) * (0.88f + 0.12f * cosf(phase * 1.3f));
    const float amp1 = (6.5f + 17.5f * bloom) * (0.88f + 0.12f * sinf(phase * 1.5f + 0.4f));
    const float amp2 = (6.8f + 18.0f * bloom) * (0.88f + 0.12f * cosf(phase * 1.1f + 0.9f));
    const float max_amp = fmaxf(amp0, fmaxf(amp1, amp2));
    const float siri_v_limit = max_amp + 7.5f;
    /* Subtle breathing chromatic tint on stationary/morphed rim */
    const float cos_p = cosf(phase);
    const float sin_p = sinf(phase);

    /* Clear canvas and compute tight dirty bounding box for fast ARMv7 render. */
    memset(buf, 0, (size_t)stride_bytes * (size_t)canvas_h);
    const float head_ext_x = bx + shadow_spread + 2.0f;
    const float head_ext_y = by + shadow_spread + 2.0f;
    float ext_x = head_ext_x;
    float ext_y = head_ext_y;
    if (has_siri) {
        float reach = tail_len + 16.0f;
        float sx = fabsf(dir_x) * reach + fabsf(dir_y) * siri_v_limit;
        float sy = fabsf(dir_y) * reach + fabsf(dir_x) * siri_v_limit;
        if (sx > ext_x) ext_x = sx;
        if (sy > ext_y) ext_y = sy;
    }
    int x0 = (int)floorf(cx - ext_x);
    int x1 = (int)ceilf(cx + ext_x);
    int y0 = (int)floorf(cy - ext_y);
    int y1 = (int)ceilf(cy + ext_y);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= canvas_w) x1 = canvas_w - 1;
    if (y1 >= canvas_h) y1 = canvas_h - 1;

    for (int py = y0; py <= y1; py++) {
        uint32_t *row = (uint32_t *)(buf + (size_t)py * (size_t)stride_bytes);
        float dy = ((float)py + 0.5f) - cy;
        float ady = fabsf(dy);
        for (int px = x0; px <= x1; px++) {
            float dx = ((float)px + 0.5f) - cx;
            float adx = fabsf(dx);
            bool in_head = (adx <= head_ext_x && ady <= head_ext_y);

            /* ---- Layer 1: Siri Chromatic Liquid Waveform Bloom (when moving) ---- */
            float sr = 0.0f, sg = 0.0f, sb = 0.0f, sa_wave = 0.0f, dark_aura = 0.0f;
            if (has_siri) {
                /* Rotate into motion-aligned coordinates (u along motion, v perpendicular). */
                float v = -dx * dir_y + dy * dir_x;
                float av = fabsf(v);
                if (av <= siri_v_limit) {
                    float u = dx * dir_x + dy * dir_y;

                    float e0 = bellf((u - u0) * inv_l0);
                    float e1 = bellf((u - u1) * inv_l1);
                    float e2 = bellf((u - u2) * inv_l2);

                    float h0 = amp0 * e0;
                    float h1 = amp1 * e1;
                    float h2 = amp2 * e2;

                    /* Crisp antialiased Siri wave ribbons (sharp liquid edge like iOS Siri). */
                    float w0 = (h0 > 0.35f) ? (1.0f - smoothstepf(h0 - 1.4f, h0 + 1.4f, av)) : 0.0f;
                    float w1 = (h1 > 0.35f) ? (1.0f - smoothstepf(h1 - 1.4f, h1 + 1.4f, av)) : 0.0f;
                    float w2 = (h2 > 0.35f) ? (1.0f - smoothstepf(h2 - 1.4f, h2 + 1.4f, av)) : 0.0f;

                    /* Razor-thin glowing Siri horizontal spine extending to silky tips. */
                    float spine_env = bellf((u - u_spine) * inv_spine);
                    float filament = (spine_env > 0.01f && av < 3.6f)
                        ? (1.0f - smoothstepf(0.35f, 1.15f + 1.45f * spine_env, av)) * (0.45f + 0.55f * spine_env) * bloom
                        : 0.0f;

                    float w_max = fmaxf(w0, fmaxf(w1, w2));
                    if (w_max > 0.002f || filament > 0.002f) {
                        /* Soft dark shadow aura around wave silhouette for contrast on white Maps. */
                        float hmax = fmaxf(h0, fmaxf(h1, h2));
                        if (hmax > 0.5f) {
                            float aura_edge = 1.0f - smoothstepf(hmax, hmax + 5.5f, av);
                            dark_aura = 0.34f * bloom * aura_edge;
                        }

                        /* Chromatic Siri synthesis:
                         *  - Lobe 0 alone: vivid Emerald Mint (0.14, 0.90, 0.56) + cyan inner rim
                         *  - Lobe 1 alone: rich Rose Crimson  (0.86, 0.14, 0.34)
                         *  - Lobe 2 alone: deep Cobalt Blue   (0.14, 0.38, 0.96)
                         *  - Lobe 1 & 2 overlap: Electric Lilac-Violet (0.68, 0.44, 1.00)
                         *  - Lobe 0 & 1 overlap (sculpted diamond center): Pure Luminous White! */
                        float ov01 = w0 * w1;
                        float ov12 = w1 * w2;
                        float ov02 = w0 * w2;

                        /* Base vibrant non-overlapping lobes */
                        float cr_w = w0 * 0.14f + w1 * 0.84f + w2 * 0.14f;
                        float cg_w = w0 * 0.88f + w1 * 0.15f + w2 * 0.38f;
                        float cb_w = w0 * 0.56f + w1 * 0.34f + w2 * 0.95f;

                        /* Electric lilac-violet where crimson + cobalt overlap (iconic Siri purple!) */
                        if (ov12 > 0.01f) {
                            float t12 = clampf(ov12 * (1.0f - 0.85f * w0), 0.0f, 1.0f);
                            cr_w = cr_w * (1.0f - t12) + 0.72f * t12;
                            cg_w = cg_w * (1.0f - t12) + 0.44f * t12;
                            cb_w = cb_w * (1.0f - t12) + 1.00f * t12;
                        }
                        /* Bright cyan glint where emerald meets cobalt edge */
                        if (ov02 > 0.01f) {
                            float t02 = clampf(ov02 * 0.65f, 0.0f, 1.0f);
                            cg_w = clampf(cg_w + 0.25f * t02, 0.0f, 1.0f);
                            cb_w = clampf(cb_w + 0.35f * t02, 0.0f, 1.0f);
                        }
                        /* Sculpted pure-white luminous Siri diamond core ONLY where emerald + crimson meet */
                        float diamond = clampf(ov01 * (0.65f + 0.35f * (1.0f - av / (h0 + 1.0f))), 0.0f, 1.0f);
                        float wh = clampf(diamond * 0.96f + filament * 0.98f, 0.0f, 1.0f);

                        float ar = clampf(cr_w * (1.0f - wh) + 0.98f * wh, 0.0f, 1.0f);
                        float ag = clampf(cg_w * (1.0f - wh) + 1.00f * wh, 0.0f, 1.0f);
                        float ab = clampf(cb_w * (1.0f - wh) + 1.00f * wh, 0.0f, 1.0f);

                        float cov = fmaxf(w_max * (0.86f * bloom + 0.14f), filament);
                        sa_wave = clampf(cov, 0.0f, 0.96f);
                        sr = ar * sa_wave;
                        sg = ag * sa_wave;
                        sb = ab * sa_wave;
                    }
                }
            }

            if (!in_head && sa_wave <= 0.002f && dark_aura <= 0.002f) continue;

            /* ---- Layer 2: Crisp Apple Pointer Head / Morphed Halo ---- */
            float sh = 0.0f, head_a = 0.0f, hr = 0.0f, hg = 0.0f, hb = 0.0f;
            if (in_head) {
                float d = sd_round_box(dx, dy, bx, by, cr);

                if (d > -1.0f && d < shadow_spread) {
                    float s = 1.0f - smoothstepf(0.0f, shadow_spread, d);
                    sh = shadow_alpha * s * s;
                }
                float inside = 1.0f - smoothstepf(-0.75f, 0.75f, d);
                float fa = inside * fill_alpha;

                float rim_outer = inside;
                float rim_inner = smoothstepf(-rim_width - 0.75f, -rim_width + 0.75f, d);
                float ra = rim_outer * rim_inner * rim_alpha;

                /* Precision click-point core dot at (0,0) — always crisp even at full Siri bloom. */
                float da = 0.0f;
                if (!morphed && adx <= 5.5f && ady <= 5.5f) {
                    float cd = sqrtf(dx * dx + dy * dy) - (pressed ? 3.2f : (2.5f + 0.8f * bloom));
                    da = (1.0f - smoothstepf(-0.7f, 0.7f, cd)) * (pressed ? 0.96f : (0.80f + 0.18f * bloom));
                }

                /* Subtle iridescent Siri tint along the rim when morphed or pressed */
                head_a = fmaxf(fmaxf(fa, ra), da);
                hr = head_a; hg = head_a; hb = head_a;
                if ((morphed || pressed) && ra > 0.05f) {
                    float ang_w = (dx * cos_p + dy * sin_p) / (fmaxf(bx, by) + 1.0f);
                    float t_c = 0.5f + 0.5f * clampf(ang_w, -1.0f, 1.0f);
                    float tr = 0.78f + 0.22f * (0.45f + 0.55f * (1.0f - t_c));
                    float tg = 0.80f + 0.20f * (0.92f * t_c + 0.45f * (1.0f - t_c));
                    float tb = 0.92f + 0.08f * 1.0f;
                    hr = head_a * tr;
                    hg = head_a * tg;
                    hb = head_a * tb;
                }
            }

            /* ---- Composite: Dark Aura/Shadow -> Siri Wave -> Crisp Pointer Head ---- */
            float bg_a = fmaxf(sh, dark_aura);
            float c1_r = sr;
            float c1_g = sg;
            float c1_b = sb;
            float c1_a = sa_wave + bg_a * (1.0f - sa_wave);

            float out_r = hr + c1_r * (1.0f - head_a);
            float out_g = hg + c1_g * (1.0f - head_a);
            float out_b = hb + c1_b * (1.0f - head_a);
            float out_a = head_a + c1_a * (1.0f - head_a);

            if (out_a <= 0.002f) continue;
            row[px] = pack_premul_rgba(out_r, out_g, out_b, out_a);
        }
    }
}

void cursor_overlay_render_rgba(uint8_t *buf, int stride_bytes,
                                int canvas_w, int canvas_h,
                                const cursor_state_t *st) {
    cursor_overlay_render_rgba_anim(buf, stride_bytes, canvas_w, canvas_h, st, NULL);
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

static bool apply_state(const cursor_state_t *st, bool new_cmd, uint64_t now,
                        cursor_state_t *last, bool *have_last,
                        bool *last_visible, int *last_pos, int *last_alpha,
                        cursor_anim_t *anim, float *vel_x, float *vel_y,
                        uint64_t *last_anim_ms, int *prev_x, int *prev_y) {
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
        *vel_x = 0.0f; *vel_y = 0.0f;
        anim->bloom = 0.0f;
        return false;
    }

    float dt = (*last_anim_ms == 0u || now <= *last_anim_ms)
        ? 0.016f
        : clampf((float)(now - *last_anim_ms) * 0.001f, 0.004f, 0.080f);
    *last_anim_ms = now;

    /* Update smoothed velocity & Siri fluid bloom spring. */
    if (!*last_visible) {
        *prev_x = (int)st->x;
        *prev_y = (int)st->y;
        *vel_x = 0.0f; *vel_y = 0.0f;
        anim->bloom = 0.0f;
    } else if (new_cmd && ((int)st->x != *prev_x || (int)st->y != *prev_y)) {
        float dx = (float)((int)st->x - *prev_x);
        float dy = (float)((int)st->y - *prev_y);
        *prev_x = (int)st->x;
        *prev_y = (int)st->y;
        float ivx = dx / dt;
        float ivy = dy / dt;
        *vel_x = 0.55f * ivx + 0.45f * (*vel_x);
        *vel_y = 0.55f * ivy + 0.45f * (*vel_y);
    } else {
        /* Exponential velocity decay when finger slows/stops (~160 ms smooth settle). */
        float decay = 1.0f - clampf(dt * 9.5f, 0.0f, 0.85f);
        *vel_x *= decay;
        *vel_y *= decay;
    }

    float speed = sqrtf((*vel_x) * (*vel_x) + (*vel_y) * (*vel_y));
    float target_bloom = ((st->flags & (CURSOR_FLAG_PRESSED | CURSOR_FLAG_MORPHED)) != 0)
        ? 0.0f
        : smoothstepf(45.0f, 900.0f, speed);

    /* Fast attack when starting to move, silky spring settle when stopping. */
    float rate = (target_bloom > anim->bloom) ? 22.0f : 10.5f;
    float prev_bloom = anim->bloom;
    anim->bloom += (target_bloom - anim->bloom) * clampf(dt * rate, 0.0f, 1.0f);
    if (anim->bloom < 0.012f && target_bloom < 0.012f) anim->bloom = 0.0f;

    if (speed > 25.0f) {
        float nx = (*vel_x) / speed;
        float ny = (*vel_y) / speed;
        /* Smooth direction slew so curve turns feel liquid rather than jerky. */
        float sl = clampf(dt * 18.0f, 0.0f, 1.0f);
        float rx = anim->dir_x + (nx - anim->dir_x) * sl;
        float ry = anim->dir_y + (ny - anim->dir_y) * sl;
        float rlen = sqrtf(rx * rx + ry * ry);
        if (rlen > 0.001f) { anim->dir_x = rx / rlen; anim->dir_y = ry / rlen; }
    }
    if (anim->bloom > 0.012f) {
        anim->phase += dt * (4.5f + 7.5f * anim->bloom);
        if (anim->phase > 628.3185f) anim->phase -= 628.3185f;
    }

    bool animating = (anim->bloom > 0.012f) || (prev_bloom > 0.012f);
    bool posted = false;
    if (shape_differs(st, last, *have_last) || animating) {
        screen_buffer_t buffers[2] = { NULL, NULL };
        uint8_t *pixels = NULL;
        int stride = 0;
        if (g_scr.get_window_property_pv(g_win, SCREEN_PROPERTY_RENDER_BUFFERS, (void **)buffers) == 0
                && buffers[0] != NULL
                && g_scr.get_buffer_property_pv(buffers[0], SCREEN_PROPERTY_POINTER, (void **)&pixels) == 0
                && pixels != NULL
                && g_scr.get_buffer_property_iv(buffers[0], SCREEN_PROPERTY_STRIDE, &stride) == 0
                && stride >= CURSOR_CANVAS_W * 4) {
            cursor_overlay_render_rgba_anim(pixels, stride, CURSOR_CANVAS_W, CURSOR_CANVAS_H, st, anim);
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
    return anim->bloom > 0.012f;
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

    cursor_anim_t anim = { 0.0f, 1.0f, 0.0f, 0.0f };
    float vel_x = 0.0f, vel_y = 0.0f;
    uint64_t last_anim_ms = 0;
    int prev_x = 512, prev_y = 240;
    bool keep_animating = false;

    for (;;) {
        cursor_state_t st;
        bool new_cmd = false;
        pthread_mutex_lock(&g_lock);
        while (!g_stop && g_pending_gen == seen_gen) {
            if (!keep_animating) {
                pthread_cond_wait(&g_cond, &g_lock);
            } else {
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_nsec += (long)CURSOR_ANIM_DT_MS * 1000000L;
                if (ts.tv_nsec >= 1000000000L) {
                    ts.tv_sec += 1;
                    ts.tv_nsec -= 1000000000L;
                }
                int rc = pthread_cond_timedwait(&g_cond, &g_lock, &ts);
                if (rc == ETIMEDOUT) break;
            }
        }
        if (g_stop) {
            pthread_mutex_unlock(&g_lock);
            break;
        }
        new_cmd = (g_pending_gen != seen_gen);
        st = g_pending;
        seen_gen = g_pending_gen;
        pthread_mutex_unlock(&g_lock);

        keep_animating = apply_state(&st, new_cmd, now_ms(), &last, &have_last,
                                     &last_visible, last_pos, &last_alpha,
                                     &anim, &vel_x, &vel_y, &last_anim_ms, &prev_x, &prev_y);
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
            LOG_INFO(LOG_MODULE, "native QNX Screen Siri-bloom cursor overlay ready (%dx%d display=%d z=%d)",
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
