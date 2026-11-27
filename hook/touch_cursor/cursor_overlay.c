/*
 * Native QNX Screen 60 Hz cursor overlay for MU1316, composited by the
 * DisplayManager as managed displayable 97 in main context 78
 * — Apple Liquid Glass / Siri Ring Cursor (ARMv7 NEON 4-pixel vectorized).
 *
 * Visual language (automotive CarPlay HIG, 1024x480 @ ~70 cm driving distance):
 * - Idle: crisp hollow white ring (R = 20 px) framed by a tight 1.4 px charcoal
 *   keyline outside the rim — invisible on dark UI, razor-sharp on bright white
 *   Apple Maps (zero muddy double-shadow), 0% CPU asleep on pthread_cond_wait.
 * - Wake-up (~260 ms): thin luminous plasma strands (electric cobalt, warm amber,
 *   neon rose + white-hot filament) swirl and tighten smoothly into the white ring.
 * - Steady glide: ONE luminous, feathered Siri bell-peak rising outward from the
 *   rim along the pull vector (clear circular aperture preserved, incandescent
 *   white spine ridge + translucent Liquid Glass radial gradient + soft halo).
 * - Vector turn (>45 deg with road-bump hysteresis): outgoing peak fades gently
 *   over ~140 ms while hue transitions smoothly to the next Siri palette color.
 * - Knob press / drag: crisp 8% compression, brighter rim, subtle frosted-white
 *   Liquid Glass hold fill (distinct tactile click/drag feedback, zero rainbow noise).
 * - Morphed (magnetized button): matching dual-tone white + charcoal keyline frame.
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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define CURSOR_HAVE_NEON 1
#else
#define CURSOR_HAVE_NEON 0
#endif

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
#define SCREEN_PROPERTY_ID_STRING       20
#define SCREEN_PROPERTY_MANAGER_STRING  152
#endif

DEFINE_LOG_MODULE(CURSOR_OVL);

/* QNX Screen display id of the 1024x480 central MMI (graphics_MMX2.conf
 * "display 4", also default-display).  Not the displaymanager.json id. */
#define CURSOR_DISPLAY_ID     4
/* DisplayManager managed-window handshake, verified by RE (common/cluster_surface.h). */
#define CURSOR_MANAGE_GROUP   "How are you gentlemen?"
#define CURSOR_MANAGER_STRING "All your base are belong to us!"
#define CURSOR_ADOPT_POLL_MS      100
#define CURSOR_ADOPT_FAST_PROBES  30   /* ~3 s of fast polling, then the 1 Hz tick */
#define CURSOR_WATCHDOG_MS    4000u
#define CURSOR_ANIM_DT_MS     16u    /* 60 Hz glide & bloom tick (matches measured 16.7 ms Display 4 vsync) */

/* ============================================================
 * Fast math helpers (zero atan2f/sinf/cosf/expf/division per pixel!)
 * ============================================================ */
#define INV_AA_EDGE   0.66666669f  /* 1.0f / 1.5f */
#define INV_KEY_EDGE  0.90909094f  /* 1.0f / 1.1f */
#define INV_PEAK_AA   0.35714287f  /* 1.0f / 2.8f soft feathered peak crest */

/* Curated high-contrast Siri Liquid Glass palette (vivid on Dark & White Maps) */
static const float k_siri_palette[4][3] = {
    { 0.14f, 0.90f, 0.78f }, /* 0: Electric Cyan-Mint */
    { 0.24f, 0.50f, 1.00f }, /* 1: Electric Cobalt */
    { 0.98f, 0.26f, 0.58f }, /* 2: Luminous Rose */
    { 1.00f, 0.56f, 0.18f }, /* 3: Warm Amber-Coral */
};

static inline float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

/* Inline min/max — avoids QNX libm PLT calls to fminf/fmaxf in ARMv7 codegen! */
static inline float minf(float a, float b) { return a < b ? a : b; }
static inline float maxf(float a, float b) { return a > b ? a : b; }

static inline float smoothstepf(float edge0, float edge1, float x) {
    float t = clampf((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static inline float smoothstep_inv(float edge0, float inv_span, float x) {
    float t = clampf((x - edge0) * inv_span, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

/* Fast rational Lorentzian glow 1 / (1 + d^2 * k)^2 — zero expf! */
static inline float glow_curve(float d, float inv_w2) {
    float q = 1.0f / (1.0f + d * d * inv_w2);
    return q * q;
}

static inline float sd_round_box(float px, float py, float bx, float by, float r) {
    float qx = fabsf(px) - (bx - r);
    float qy = fabsf(py) - (by - r);
    float ox = qx > 0.0f ? qx : 0.0f;
    float oy = qy > 0.0f ? qy : 0.0f;
    float outside = (ox > 0.0f && oy > 0.0f) ? sqrtf(ox * ox + oy * oy) : (ox + oy);
    float inside = minf(maxf(qx, qy), 0.0f);
    return outside + inside - r;
}

/* Convert internally premultiplied composited channels (r,g,b <= a) to straight
 * RGBA8888 matching Display 4 HMI (displayable 16) and maneuver_render (98),
 * neither of which sets WIN_FLAG_PREMULTIPLIED. */
static inline uint32_t pack_straight_rgba(float r, float g, float b, float a) {
    a = clampf(a, 0.0f, 1.0f);
    if (a <= 0.002f) return 0u;
    float inv_a = 1.0f / a;
    uint32_t a8 = (uint32_t)(a * 255.0f + 0.5f);
    uint32_t r8 = (uint32_t)(clampf(r * inv_a, 0.0f, 1.0f) * 255.0f + 0.5f);
    uint32_t g8 = (uint32_t)(clampf(g * inv_a, 0.0f, 1.0f) * 255.0f + 0.5f);
    uint32_t b8 = (uint32_t)(clampf(b * inv_a, 0.0f, 1.0f) * 255.0f + 0.5f);
    return (a8 << 24) | (b8 << 16) | (g8 << 8) | r8;
}

typedef struct {
    float R;              /* Ring baseline radius (fixed ~20 px during glide, 18.4 px pressed) */
    float ring_half_w;    /* Crisp white ring half-thickness */
    float press_fill;     /* Subtle Liquid Glass frosted-white hold fill when knob pressed */
    float bloom;          /* Primary luminous Siri peak [0..1] */
    float turn_bloom;     /* Brief soft residual turn peak [0..1] */
    float wake_env;       /* Variant 2 glowing plasma strands wake envelope [0..1] */
    float dir_x, dir_y;   /* Primary pull direction */
    float dir2_x, dir2_y; /* Outgoing turn direction */
    float col1_r, col1_g, col1_b;
    float col2_r, col2_g, col2_b;
    float amp1, amp2;     /* Peak heights (outward from ring baseline) */
    /* Precomputed Chebyshev phase rotations for Variant 2 wake strands (zero trig in loop) */
    float cb1, sb1, cb2, sb2;
    float co1, so1, co2, so2, co3, so3;
    float cp1, sp1, cp2, sp2;
    float cw2, sw2;
    float inner_r2, outer_r2;
} ring_params_t;

#if CURSOR_HAVE_NEON
static inline float32x4_t neon_smoothstep_inv(float32x4_t edge0, float32x4_t inv_span,
                                              float32x4_t x, float32x4_t vzero,
                                              float32x4_t vone, float32x4_t vthree) {
    float32x4_t t = vminq_f32(vone, vmaxq_f32(vzero, vmulq_f32(vsubq_f32(x, edge0), inv_span)));
    return vmulq_f32(vmulq_f32(t, t), vsubq_f32(vthree, vaddq_f32(t, t)));
}

static inline float32x4_t neon_rsqrt(float32x4_t x) {
    float32x4_t r = vrsqrteq_f32(x);
    return vmulq_f32(r, vrsqrtsq_f32(vmulq_f32(x, r), r));
}

static inline float32x4_t neon_rcp(float32x4_t x) {
    float32x4_t r = vrecpeq_f32(x);
    return vmulq_f32(r, vrecpsq_f32(x, r));
}

static inline float32x4_t neon_glow(float32x4_t d, float32x4_t inv_w2, float32x4_t vone) {
    float32x4_t q = neon_rcp(vmlaq_f32(vone, vmulq_f32(d, d), inv_w2));
    return vmulq_f32(q, q);
}

/* Evaluate one luminous outward Siri peak in 4-wide NEON (translucent Liquid Glass light,
 * crisp incandescent ridge at rim, feathered crest + silky outer halo, clean inner aperture). */
static inline void neon_add_luminous_peak(float32x4_t c1, float32x4_t s1, float32x4_t dv,
                                          float dir_x, float dir_y, float amp, float strength,
                                          float cr, float cg, float cb,
                                          float32x4_t *er, float32x4_t *eg, float32x4_t *eb,
                                          float32x4_t *w_cov, float32x4_t *dark_lift,
                                          float32x4_t vzero, float32x4_t vone, float32x4_t vthree) {
    float32x4_t al = vmlaq_f32(vmulq_f32(c1, vdupq_n_f32(dir_x)), s1, vdupq_n_f32(dir_y));
    float32x4_t s_ang = vmaxq_f32(vzero, vsubq_f32(vone, vmulq_f32(vdupq_n_f32(1.45f), vsubq_f32(vone, al))));
    float32x4_t env = vmulq_f32(vmulq_f32(s_ang, s_ang), s_ang);
    float32x4_t h = vmulq_f32(vdupq_n_f32(amp), env);

    /* Outward-growing peak (dv >= 0) with tiny soft feather into rim (-1.6..0) so aperture stays 100% clear! */
    float32x4_t in_mask = neon_smoothstep_inv(vdupq_n_f32(-1.6f), vdupq_n_f32(0.555556f), dv, vzero, vone, vthree);
    float32x4_t out_mask = vsubq_f32(vone, neon_smoothstep_inv(vsubq_f32(h, vdupq_n_f32(1.4f)),
                                                               vdupq_n_f32(INV_PEAK_AA), dv, vzero, vone, vthree));
    float32x4_t body = vbslq_f32(vcgtq_f32(h, vdupq_n_f32(0.35f)), vmulq_f32(in_mask, out_mask), vzero);

    /* Radial Liquid Glass depth: brighter/denser near ring base, smoothly feathered toward peak tip */
    float32x4_t u_rad = vminq_f32(vone, vmaxq_f32(vzero, vmulq_f32(dv, neon_rcp(vmaxq_f32(h, vdupq_n_f32(1.0f))))));
    float32x4_t rad_fall = vsubq_f32(vone, vmulq_f32(vdupq_n_f32(0.52f), vmulq_f32(u_rad, u_rad)));

    /* Incandescent white-tinted ridge right along the white rim inside the peak */
    float32x4_t ridge = vmulq_f32(vmulq_f32(body, env), neon_glow(vsubq_f32(dv, vdupq_n_f32(1.0f)), vdupq_n_f32(0.18f), vone));

    /* Silky atmospheric outer glow beyond peak crest (no hard sticker edge!) */
    float32x4_t d_out = vmaxq_f32(vzero, vsubq_f32(dv, h));
    float32x4_t halo = vbslq_f32(vcgtq_f32(h, vdupq_n_f32(0.5f)),
        vmulq_f32(vmulq_f32(in_mask, env), vmulq_f32(neon_glow(d_out, vdupq_n_f32(0.065f), vone), vdupq_n_f32(0.42f))),
        vzero);

    float32x4_t inten = vmulq_f32(vdupq_n_f32(strength), vmlaq_f32(halo, body, vmulq_f32(rad_fall, vdupq_n_f32(0.86f))));
    float32x4_t w_ridge = vmulq_f32(ridge, vdupq_n_f32(0.58f * strength));

    *er = vaddq_f32(vmlaq_f32(*er, inten, vdupq_n_f32(cr)), w_ridge);
    *eg = vaddq_f32(vmlaq_f32(*eg, inten, vdupq_n_f32(cg)), w_ridge);
    *eb = vaddq_f32(vmlaq_f32(*eb, inten, vdupq_n_f32(cb)), w_ridge);

    /* Subtle dark contrast lift only beneath peak body so colors stay vivid on White Apple Maps */
    float32x4_t dl = vmulq_f32(vmulq_f32(body, rad_fall), vdupq_n_f32(0.32f * strength));
    *dark_lift = vmaxq_f32(*dark_lift, dl);
    *w_cov = vmaxq_f32(*w_cov, vminq_f32(vdupq_n_f32(0.88f), vaddq_f32(inten, w_ridge)));
}

/* 4-pixel-wide ARMv7 NEON Apple Liquid Glass / Siri Ring Shader (ALL modes vectorized!). */
static inline void render_ring_span_neon(uint32_t *row, int x_start, int x_end,
                                         float dy, float cx, const ring_params_t *rp,
                                         bool has_w1, bool has_w2, bool has_wake, bool has_press) {
    const float32x4_t vzero  = vdupq_n_f32(0.0f);
    const float32x4_t vone   = vdupq_n_f32(1.0f);
    const float32x4_t vtwo   = vdupq_n_f32(2.0f);
    const float32x4_t vthree = vdupq_n_f32(3.0f);
    const float32x4_t v_05   = vdupq_n_f32(0.5f);
    const float32x4_t v_255  = vdupq_n_f32(255.0f);
    const float32x4_t v_002  = vdupq_n_f32(0.002f);
    const float32x4_t v_eps  = vdupq_n_f32(1e-5f);
    const float32x4_t v_R    = vdupq_n_f32(rp->R);
    const float32x4_t v_rhw  = vdupq_n_f32(rp->ring_half_w);
    const float32x4_t v_iaa  = vdupq_n_f32(INV_AA_EDGE);
    const float32x4_t v_ike  = vdupq_n_f32(INV_KEY_EDGE);
    const float32x4_t v_dy   = vdupq_n_f32(dy);
    const float32x4_t v_dy2  = vdupq_n_f32(dy * dy);
    const float32x4_t v_in2  = vdupq_n_f32(rp->inner_r2);
    const float32x4_t v_out2 = vdupq_n_f32(rp->outer_r2);
    const float32x4_t v_step = vdupq_n_f32(4.0f);

    const float dx0 = ((float)x_start + 0.5f) - cx;
    const float dx_init[4] = { dx0, dx0 + 1.0f, dx0 + 2.0f, dx0 + 3.0f };
    float32x4_t vdx = vld1q_f32(dx_init);

    for (int px = x_start; px <= x_end; px += 4, vdx = vaddq_f32(vdx, v_step)) {
        float32x4_t r2 = vmlaq_f32(v_dy2, vdx, vdx);
        uint32x4_t in_ann = vandq_u32(vcgeq_f32(r2, v_in2), vcleq_f32(r2, v_out2));
        uint64x2_t m64 = vreinterpretq_u64_u32(in_ann);
        if ((vgetq_lane_u64(m64, 0) | vgetq_lane_u64(m64, 1)) == 0u) {
            vst1q_u32(row + px, vdupq_n_u32(0u));
            continue;
        }

        float32x4_t r2_safe = vmaxq_f32(r2, v_eps);
        float32x4_t inv_r = neon_rsqrt(r2_safe);
        float32x4_t dist  = vmulq_f32(r2_safe, inv_r);
        float32x4_t c1    = vmulq_f32(vdx, inv_r);
        float32x4_t s1    = vmulq_f32(v_dy, inv_r);
        float32x4_t dv    = vsubq_f32(dist, v_R);
        float32x4_t av    = vabsq_f32(dv);

        float32x4_t er = vzero, eg = vzero, eb = vzero;
        float32x4_t w_cov = vzero, dark_lift = vzero;

        /* 1. Primary luminous outward Siri peak */
        if (has_w1) {
            neon_add_luminous_peak(c1, s1, dv, rp->dir_x, rp->dir_y, rp->amp1, rp->bloom,
                                   rp->col1_r, rp->col1_g, rp->col1_b,
                                   &er, &eg, &eb, &w_cov, &dark_lift, vzero, vone, vthree);
        }
        /* 2. Soft fading residual peak during vector turn */
        if (has_w2) {
            neon_add_luminous_peak(c1, s1, dv, rp->dir2_x, rp->dir2_y, rp->amp2, rp->turn_bloom,
                                   rp->col2_r, rp->col2_g, rp->col2_b,
                                   &er, &eg, &eb, &w_cov, &dark_lift, vzero, vone, vthree);
        }
        /* 3. Variant 2 Luminous Multi-Strand Wake (blue, amber-orange, rose-pink + white filament) */
        if (has_wake) {
            float32x4_t c2 = vsubq_f32(vmulq_f32(vtwo, vmulq_f32(c1, c1)), vone);
            float32x4_t s2 = vmulq_f32(vtwo, vmulq_f32(s1, c1));
            float32x4_t c3 = vsubq_f32(vmulq_f32(c2, c1), vmulq_f32(s2, s1));
            float32x4_t s3 = vmlaq_f32(vmulq_f32(s2, c1), c2, s1);

            float32x4_t vwk = vdupq_n_f32(rp->wake_env);
            float32x4_t b1 = vmlaq_f32(vmulq_f32(c1, vdupq_n_f32(rp->cb1)), s1, vdupq_n_f32(rp->sb1));
            float32x4_t b2 = vmlaq_f32(vmulq_f32(c2, vdupq_n_f32(rp->cb2)), s2, vdupq_n_f32(rp->sb2));
            float32x4_t o1 = vmlaq_f32(vmulq_f32(c1, vdupq_n_f32(rp->co1)), s1, vdupq_n_f32(rp->so1));
            float32x4_t o2 = vmlaq_f32(vmulq_f32(c2, vdupq_n_f32(rp->co2)), s2, vdupq_n_f32(rp->so2));
            float32x4_t o3 = vmlaq_f32(vmulq_f32(c3, vdupq_n_f32(rp->co3)), s3, vdupq_n_f32(rp->so3));
            float32x4_t p1 = vmlaq_f32(vmulq_f32(c1, vdupq_n_f32(rp->cp1)), s1, vdupq_n_f32(rp->sp1));
            float32x4_t p2 = vmlaq_f32(vmulq_f32(c2, vdupq_n_f32(rp->cp2)), s2, vdupq_n_f32(rp->sp2));
            float32x4_t w2 = vmlaq_f32(vmulq_f32(c2, vdupq_n_f32(rp->cw2)), s2, vdupq_n_f32(rp->sw2));

            float32x4_t db = vsubq_f32(dv, vmulq_f32(vwk, vmlaq_f32(vmulq_f32(vdupq_n_f32(2.8f), b1), vdupq_n_f32(2.1f), b2)));
            float32x4_t d_o = vsubq_f32(dv, vmulq_f32(vwk, vmlaq_f32(vmlaq_f32(vmulq_f32(vdupq_n_f32(3.3f), o1), vdupq_n_f32(2.4f), o2), vdupq_n_f32(1.1f), o3)));
            float32x4_t dp = vsubq_f32(dv, vmulq_f32(vwk, vmlaq_f32(vmulq_f32(vdupq_n_f32(2.6f), p1), vdupq_n_f32(2.0f), p2)));
            float32x4_t dw = vsubq_f32(dv, vmulq_f32(vwk, vmulq_f32(vdupq_n_f32(1.4f), w2)));

            float32x4_t mb = vmlaq_f32(vdupq_n_f32(0.68f), vdupq_n_f32(0.32f), b1);
            float32x4_t mo = vmlaq_f32(vdupq_n_f32(0.65f), vdupq_n_f32(0.35f), o1);
            float32x4_t mp = vmlaq_f32(vdupq_n_f32(0.64f), vdupq_n_f32(0.36f), p1);

            float32x4_t gbc = neon_glow(db,  vdupq_n_f32(0.62f), vone);
            float32x4_t gbh = neon_glow(db,  vdupq_n_f32(0.045f), vone);
            float32x4_t goc = neon_glow(d_o, vdupq_n_f32(0.58f), vone);
            float32x4_t goh = neon_glow(d_o, vdupq_n_f32(0.038f), vone);
            float32x4_t gpc = neon_glow(dp,  vdupq_n_f32(0.65f), vone);
            float32x4_t gph = neon_glow(dp,  vdupq_n_f32(0.050f), vone);
            float32x4_t gwc = neon_glow(dw,  vdupq_n_f32(1.05f), vone);

            float32x4_t wr = vmulq_f32(vwk, vmlaq_f32(vmlaq_f32(vmlaq_f32(vmulq_f32(gwc, vdupq_n_f32(0.82f)),
                mb, vmlaq_f32(vmulq_f32(gbc, vdupq_n_f32(0.24f)), gbh, vdupq_n_f32(0.14f))),
                mo, vmlaq_f32(vmulq_f32(goc, vdupq_n_f32(1.26f)), goh, vdupq_n_f32(0.68f))),
                mp, vmlaq_f32(vmulq_f32(gpc, vdupq_n_f32(1.04f)), gph, vdupq_n_f32(0.42f))));
            float32x4_t wg = vmulq_f32(vwk, vmlaq_f32(vmlaq_f32(vmlaq_f32(vmulq_f32(gwc, vdupq_n_f32(0.82f)),
                mb, vmlaq_f32(vmulq_f32(gbc, vdupq_n_f32(0.46f)), gbh, vdupq_n_f32(0.26f))),
                mo, vmlaq_f32(vmulq_f32(goc, vdupq_n_f32(0.56f)), goh, vdupq_n_f32(0.26f))),
                mp, vmlaq_f32(vmulq_f32(gpc, vdupq_n_f32(0.22f)), gph, vdupq_n_f32(0.10f))));
            float32x4_t wb = vmulq_f32(vwk, vmlaq_f32(vmlaq_f32(vmlaq_f32(vmulq_f32(gwc, vdupq_n_f32(0.92f)),
                mb, vmlaq_f32(vmulq_f32(gbc, vdupq_n_f32(1.30f)), gbh, vdupq_n_f32(0.76f))),
                mo, vmlaq_f32(vmulq_f32(goc, vdupq_n_f32(0.14f)), goh, vdupq_n_f32(0.05f))),
                mp, vmlaq_f32(vmulq_f32(gpc, vdupq_n_f32(0.74f)), gph, vdupq_n_f32(0.32f))));

            er = vaddq_f32(er, wr); eg = vaddq_f32(eg, wg); eb = vaddq_f32(eb, wb);
            float32x4_t w_en = vmaxq_f32(wr, vmaxq_f32(wg, wb));
            w_cov = vmaxq_f32(w_cov, vminq_f32(vdupq_n_f32(0.96f), vmulq_f32(w_en, vdupq_n_f32(0.92f))));
            float32x4_t dmin = vminq_f32(vminq_f32(vabsq_f32(db), vabsq_f32(d_o)), vminq_f32(vabsq_f32(dp), vabsq_f32(dw)));
            dark_lift = vmaxq_f32(dark_lift, vmulq_f32(vmulq_f32(vwk, vdupq_n_f32(0.42f)), neon_glow(dmin, vdupq_n_f32(0.032f), vone)));
        }

        /* Filmic hot-core shoulder -> overlapping plasma/peaks glow pure white! */
        float32x4_t energy = vmaxq_f32(er, vmaxq_f32(eg, eb));
        float32x4_t hot = vmulq_f32(vmaxq_f32(vzero, vsubq_f32(energy, vdupq_n_f32(0.88f))), vdupq_n_f32(0.50f));
        float32x4_t ar = vminq_f32(vone, vaddq_f32(er, hot));
        float32x4_t ag = vminq_f32(vone, vaddq_f32(eg, hot));
        float32x4_t ab = vminq_f32(vone, vaddq_f32(eb, hot));
        float32x4_t wa = vminq_f32(vdupq_n_f32(0.96f), w_cov);
        float32x4_t sr = vmulq_f32(ar, wa);
        float32x4_t sg = vmulq_f32(ag, wa);
        float32x4_t sb = vmulq_f32(ab, wa);

        /* 4. Dual-Tone Apple Ring: crisp pure-white rim + tight 1.4 px charcoal keyline OUTSIDE rim */
        float32x4_t ring_d = vsubq_f32(av, v_rhw);
        float32x4_t ring_a = vmulq_f32(vsubq_f32(vone, neon_smoothstep_inv(vdupq_n_f32(-0.75f), v_iaa, ring_d, vzero, vone, vthree)),
                                       vdupq_n_f32(0.98f));

        /* Subtle frosted Liquid Glass hold fill when physical knob is pressed */
        float32x4_t fill_a = vzero;
        if (has_press) {
            float32x4_t inside_ring = vsubq_f32(vone, neon_smoothstep_inv(vdupq_n_f32(-0.5f), v_iaa, dv, vzero, vone, vthree));
            fill_a = vmulq_f32(inside_ring, vdupq_n_f32(rp->press_fill));
        }
        float32x4_t head_a = vmaxq_f32(ring_a, fill_a);

        /* Tight charcoal outer keyline (dv in [rhw .. rhw + 1.55]) + subtle inner hairline (0.28) */
        float32x4_t ko_in  = neon_smoothstep_inv(vsubq_f32(v_rhw, vdupq_n_f32(0.3f)), v_ike, dv, vzero, vone, vthree);
        float32x4_t ko_out = vsubq_f32(vone, neon_smoothstep_inv(vaddq_f32(v_rhw, vdupq_n_f32(1.05f)), v_ike, dv, vzero, vone, vthree));
        float32x4_t key_outer = vmulq_f32(vmulq_f32(ko_in, ko_out), vdupq_n_f32(0.64f));
        float32x4_t key_inner = vmulq_f32(
            vmulq_f32(neon_smoothstep_inv(vsubq_f32(v_rhw, vdupq_n_f32(0.2f)), v_ike, vnegq_f32(dv), vzero, vone, vthree),
                      vsubq_f32(vone, neon_smoothstep_inv(vaddq_f32(v_rhw, vdupq_n_f32(0.7f)), v_ike, vnegq_f32(dv), vzero, vone, vthree))),
            vdupq_n_f32(0.28f));
        float32x4_t bg_a = vmaxq_f32(vmaxq_f32(key_outer, key_inner), dark_lift);

        /* Composite: Charcoal Keyline/Lift -> Luminous Siri Wave -> Crisp White Ring/Hold Fill */
        float32x4_t c1_a = vmlaq_f32(wa, bg_a, vsubq_f32(vone, wa));
        float32x4_t inv_ha = vsubq_f32(vone, head_a);

        float32x4_t out_r = vmlaq_f32(head_a, sr, inv_ha);
        float32x4_t out_g = vmlaq_f32(head_a, sg, inv_ha);
        float32x4_t out_b = vmlaq_f32(head_a, sb, inv_ha);
        float32x4_t out_a = vminq_f32(vone, vmlaq_f32(head_a, c1_a, inv_ha));

        uint32x4_t vis = vandq_u32(in_ann, vcgtq_f32(out_a, v_002));
        float32x4_t safe_a = vbslq_f32(vis, out_a, vone);
        float32x4_t inv_a = vrecpeq_f32(safe_a);
        inv_a = vmulq_f32(inv_a, vrecpsq_f32(safe_a, inv_a));
        inv_a = vmulq_f32(inv_a, vrecpsq_f32(safe_a, inv_a));
        out_r = vbslq_f32(vis, vminq_f32(vone, vmaxq_f32(vzero, vmulq_f32(out_r, inv_a))), vzero);
        out_g = vbslq_f32(vis, vminq_f32(vone, vmaxq_f32(vzero, vmulq_f32(out_g, inv_a))), vzero);
        out_b = vbslq_f32(vis, vminq_f32(vone, vmaxq_f32(vzero, vmulq_f32(out_b, inv_a))), vzero);
        out_a = vbslq_f32(vis, out_a, vzero);

        uint32x4_t r8 = vcvtq_u32_f32(vmlaq_f32(v_05, out_r, v_255));
        uint32x4_t g8 = vcvtq_u32_f32(vmlaq_f32(v_05, out_g, v_255));
        uint32x4_t b8 = vcvtq_u32_f32(vmlaq_f32(v_05, out_b, v_255));
        uint32x4_t a8 = vcvtq_u32_f32(vmlaq_f32(v_05, out_a, v_255));

        uint32x4_t px32 = vorrq_u32(
            vorrq_u32(r8, vshlq_n_u32(g8, 8)),
            vorrq_u32(vshlq_n_u32(b8, 16), vshlq_n_u32(a8, 24)));
        vst1q_u32(row + px, px32);
    }
}
#endif /* CURSOR_HAVE_NEON */

/* Portable scalar luminous peak (exact math match to ARMv7 NEON). */
static inline void scalar_add_luminous_peak(float c1, float s1, float dv,
                                            float dir_x, float dir_y, float amp, float strength,
                                            float cr, float cg, float cb,
                                            float *er, float *eg, float *eb,
                                            float *w_cov, float *dark_lift) {
    float al = c1 * dir_x + s1 * dir_y;
    float s_ang = 1.0f - 1.45f * (1.0f - al);
    if (s_ang <= 0.0f) return;
    float env = s_ang * s_ang * s_ang;
    float h = amp * env;
    if (h <= 0.35f) return;

    float in_mask = smoothstep_inv(-1.6f, 0.555556f, dv);
    if (in_mask <= 0.001f) return;
    float out_mask = 1.0f - smoothstep_inv(h - 1.4f, INV_PEAK_AA, dv);
    float body = in_mask * out_mask;

    float u_rad = clampf(dv / maxf(h, 1.0f), 0.0f, 1.0f);
    float rad_fall = 1.0f - 0.52f * u_rad * u_rad;
    float ridge = body * env * glow_curve(dv - 1.0f, 0.18f);

    float d_out = dv > h ? (dv - h) : 0.0f;
    float halo = (h > 0.5f) ? (in_mask * env * glow_curve(d_out, 0.065f) * 0.42f) : 0.0f;

    float inten = strength * (body * rad_fall * 0.86f + halo);
    float w_ridge = ridge * 0.58f * strength;

    *er += inten * cr + w_ridge;
    *eg += inten * cg + w_ridge;
    *eb += inten * cb + w_ridge;

    float dl = body * rad_fall * 0.32f * strength;
    if (dl > *dark_lift) *dark_lift = dl;
    float cov = minf(0.88f, inten + w_ridge);
    if (cov > *w_cov) *w_cov = cov;
}

static inline uint32_t render_ring_pixel_scalar(float dx, float dy, float dy2,
                                                const ring_params_t *rp,
                                                bool has_w1, bool has_w2,
                                                bool has_wake, bool has_press) {
    float r2 = dx * dx + dy2;
    if (r2 < rp->inner_r2 || r2 > rp->outer_r2) return 0u;
    float dist = sqrtf(r2);
    float inv_r = (dist > 1e-4f) ? (1.0f / dist) : 0.0f;
    float c1 = dx * inv_r;
    float s1 = dy * inv_r;
    float dv = dist - rp->R;
    float av = fabsf(dv);

    float er = 0.0f, eg = 0.0f, eb = 0.0f;
    float w_cov = 0.0f, dark_lift = 0.0f;

    if (has_w1) {
        scalar_add_luminous_peak(c1, s1, dv, rp->dir_x, rp->dir_y, rp->amp1, rp->bloom,
                                 rp->col1_r, rp->col1_g, rp->col1_b, &er, &eg, &eb, &w_cov, &dark_lift);
    }
    if (has_w2) {
        scalar_add_luminous_peak(c1, s1, dv, rp->dir2_x, rp->dir2_y, rp->amp2, rp->turn_bloom,
                                 rp->col2_r, rp->col2_g, rp->col2_b, &er, &eg, &eb, &w_cov, &dark_lift);
    }
    if (has_wake) {
        float c2 = 2.0f * c1 * c1 - 1.0f;
        float s2 = 2.0f * s1 * c1;
        float c3 = c2 * c1 - s2 * s1;
        float s3 = s2 * c1 + c2 * s1;

        float wk = rp->wake_env;
        float b1 = c1 * rp->cb1 + s1 * rp->sb1;
        float b2 = c2 * rp->cb2 + s2 * rp->sb2;
        float o1 = c1 * rp->co1 + s1 * rp->so1;
        float o2 = c2 * rp->co2 + s2 * rp->so2;
        float o3 = c3 * rp->co3 + s3 * rp->so3;
        float p1 = c1 * rp->cp1 + s1 * rp->sp1;
        float p2 = c2 * rp->cp2 + s2 * rp->sp2;
        float w2 = c2 * rp->cw2 + s2 * rp->sw2;

        float db  = dv - wk * (2.8f * b1 + 2.1f * b2);
        float d_o = dv - wk * (3.3f * o1 + 2.4f * o2 + 1.1f * o3);
        float dp  = dv - wk * (2.6f * p1 + 2.0f * p2);
        float dw  = dv - wk * (1.4f * w2);

        float mb = 0.68f + 0.32f * b1;
        float mo = 0.65f + 0.35f * o1;
        float mp = 0.64f + 0.36f * p1;

        float gbc = glow_curve(db,  0.62f), gbh = glow_curve(db,  0.045f);
        float goc = glow_curve(d_o, 0.58f), goh = glow_curve(d_o, 0.038f);
        float gpc = glow_curve(dp,  0.65f), gph = glow_curve(dp,  0.050f);
        float gwc = glow_curve(dw,  1.05f);

        float wr = wk * ((gbc * 0.24f + gbh * 0.14f) * mb + (goc * 1.26f + goh * 0.68f) * mo + (gpc * 1.04f + gph * 0.42f) * mp + gwc * 0.82f);
        float wg = wk * ((gbc * 0.46f + gbh * 0.26f) * mb + (goc * 0.56f + goh * 0.26f) * mo + (gpc * 0.22f + gph * 0.10f) * mp + gwc * 0.82f);
        float wb = wk * ((gbc * 1.30f + gbh * 0.76f) * mb + (goc * 0.14f + goh * 0.05f) * mo + (gpc * 0.74f + gph * 0.32f) * mp + gwc * 0.92f);

        er += wr; eg += wg; eb += wb;
        float w_en = maxf(wr, maxf(wg, wb));
        float wc = minf(0.96f, w_en * 0.92f);
        if (wc > w_cov) w_cov = wc;
        float dmin = minf(minf(fabsf(db), fabsf(d_o)), minf(fabsf(dp), fabsf(dw)));
        float dl = wk * 0.42f * glow_curve(dmin, 0.032f);
        if (dl > dark_lift) dark_lift = dl;
    }

    float energy = maxf(er, maxf(eg, eb));
    float hot = (energy > 0.88f) ? ((energy - 0.88f) * 0.50f) : 0.0f;
    float wa = minf(0.96f, w_cov);
    float sr = minf(1.0f, er + hot) * wa;
    float sg = minf(1.0f, eg + hot) * wa;
    float sb = minf(1.0f, eb + hot) * wa;

    /* Dual-tone Apple ring: crisp white rim + tight charcoal keyline outside */
    float ring_d = av - rp->ring_half_w;
    float ring_a = (1.0f - smoothstep_inv(-0.75f, INV_AA_EDGE, ring_d)) * 0.98f;
    float fill_a = has_press ? ((1.0f - smoothstep_inv(-0.5f, INV_AA_EDGE, dv)) * rp->press_fill) : 0.0f;
    float head_a = maxf(ring_a, fill_a);

    float ko = smoothstep_inv(rp->ring_half_w - 0.3f, INV_KEY_EDGE, dv)
             * (1.0f - smoothstep_inv(rp->ring_half_w + 1.05f, INV_KEY_EDGE, dv)) * 0.64f;
    float ki = smoothstep_inv(rp->ring_half_w - 0.2f, INV_KEY_EDGE, -dv)
             * (1.0f - smoothstep_inv(rp->ring_half_w + 0.70f, INV_KEY_EDGE, -dv)) * 0.28f;
    float bg_a = maxf(maxf(ko, ki), dark_lift);

    float c1_a = wa + bg_a * (1.0f - wa);
    float inv_ha = 1.0f - head_a;
    float out_r = head_a + sr * inv_ha;
    float out_g = head_a + sg * inv_ha;
    float out_b = head_a + sb * inv_ha;
    float out_a = head_a + c1_a * inv_ha;

    if (out_a <= 0.002f) return 0u;
    return pack_straight_rgba(out_r, out_g, out_b, out_a);
}

/* Dual-tone white + tight charcoal keyline rounded-rect highlight for magnetized buttons. */
static void render_morphed_rgba(uint8_t *buf, int stride_bytes, int canvas_w, int canvas_h,
                                const cursor_state_t *st) {
    const bool pressed = (st->flags & CURSOR_FLAG_PRESSED) != 0;
    float w = (float)st->morph_w;
    float h = (float)st->morph_h;
    if (w > (float)(canvas_w - 16)) w = (float)(canvas_w - 16);
    if (h > (float)(canvas_h - 16)) h = (float)(canvas_h - 16);
    if (pressed) { w *= 0.94f; h *= 0.94f; }
    const float bx = w * 0.5f, by = h * 0.5f;
    const float cr = minf(16.0f, minf(bx, by) * 0.55f);
    const float cx = (float)canvas_w * 0.5f, cy = (float)canvas_h * 0.5f;
    const float fill_alpha = pressed ? 0.24f : 0.14f;
    const float rim_alpha  = pressed ? 0.99f : 0.96f;

    int x0 = (int)floorf(cx - bx - 4.5f); if (x0 < 0) x0 = 0;
    int x1 = (int)ceilf(cx + bx + 4.5f);  if (x1 >= canvas_w) x1 = canvas_w - 1;
    int y0 = (int)floorf(cy - by - 4.5f); if (y0 < 0) y0 = 0;
    int y1 = (int)ceilf(cy + by + 4.5f);  if (y1 >= canvas_h) y1 = canvas_h - 1;

    if (y0 > 0) memset(buf, 0, (size_t)stride_bytes * (size_t)y0);
    if (y1 + 1 < canvas_h) {
        memset(buf + (size_t)(y1 + 1) * (size_t)stride_bytes, 0,
               (size_t)stride_bytes * (size_t)(canvas_h - 1 - y1));
    }
    for (int py = y0; py <= y1; py++) {
        uint32_t *row = (uint32_t *)(buf + (size_t)py * (size_t)stride_bytes);
        if (x0 > 0) memset(row, 0, (size_t)x0 * 4u);
        if (x1 + 1 < canvas_w) memset(row + x1 + 1, 0, (size_t)(canvas_w - 1 - x1) * 4u);
        float dy = ((float)py + 0.5f) - cy;
        for (int px = x0; px <= x1; px++) {
            float dx = ((float)px + 0.5f) - cx;
            float d = sd_round_box(dx, dy, bx, by, cr);
            float inside = 1.0f - smoothstep_inv(-0.75f, INV_AA_EDGE, d);
            float fa = inside * fill_alpha;
            float ra = inside * smoothstep_inv(-2.5f - 0.75f, INV_AA_EDGE, d) * rim_alpha;
            float head_a = maxf(fa, ra);
            /* Tight charcoal outer keyline matching the idle white ring */
            float key = smoothstep_inv(-0.2f, INV_KEY_EDGE, d)
                      * (1.0f - smoothstep_inv(1.35f, INV_KEY_EDGE, d)) * 0.62f;
            float out_a = head_a + key * (1.0f - head_a);
            row[px] = (out_a > 0.002f) ? pack_straight_rgba(head_a, head_a, head_a, out_a) : 0u;
        }
    }
}

void cursor_overlay_render_rgba_anim(uint8_t *buf, int stride_bytes,
                                     int canvas_w, int canvas_h,
                                     const cursor_state_t *st,
                                     const cursor_anim_t *anim) {
    if (!buf || stride_bytes < canvas_w * 4 || canvas_w <= 0 || canvas_h <= 0 || !st) return;

    const bool pressed = (st->flags & CURSOR_FLAG_PRESSED) != 0;
    const bool morphed = (st->flags & CURSOR_FLAG_MORPHED) != 0
                         && st->morph_w >= 32 && st->morph_h >= 32;
    const float phase = anim ? anim->phase : 0.0f;

    if (morphed) {
        render_morphed_rgba(buf, stride_bytes, canvas_w, canvas_h, st);
        return;
    }

    const float bloom      = (anim && !pressed) ? clampf(anim->bloom, 0.0f, 1.0f) : 0.0f;
    const float turn_bloom = (anim && !pressed) ? clampf(anim->turn_bloom, 0.0f, 1.0f) : 0.0f;
    const float wake_env   = (anim && !pressed) ? clampf(anim->wake_env, 0.0f, 1.0f) : 0.0f;
    const bool  has_w1     = (bloom > 0.015f);
    const bool  has_w2     = (turn_bloom > 0.015f);
    const bool  has_wake   = (wake_env > 0.015f);

    ring_params_t rp;
    memset(&rp, 0, sizeof(rp));
    /* Keep ring radius rock-steady during glide; crisp 8% tactile compression when pressed! */
    rp.R           = pressed ? 18.4f : 20.0f;
    rp.ring_half_w = pressed ? 1.65f : 1.35f;
    rp.press_fill  = pressed ? 0.22f : 0.0f;
    rp.bloom       = bloom;
    rp.turn_bloom  = turn_bloom;
    rp.wake_env    = wake_env;

    rp.dir_x  = (anim && (anim->dir_x != 0.0f || anim->dir_y != 0.0f)) ? anim->dir_x : 1.0f;
    rp.dir_y  = (anim && (anim->dir_x != 0.0f || anim->dir_y != 0.0f)) ? anim->dir_y : 0.0f;
    rp.dir2_x = (anim && (anim->dir2_x != 0.0f || anim->dir2_y != 0.0f)) ? anim->dir2_x : -1.0f;
    rp.dir2_y = (anim && (anim->dir2_x != 0.0f || anim->dir2_y != 0.0f)) ? anim->dir2_y : 0.0f;

    uint8_t c1_i = anim ? (anim->color_idx & 3u) : 0u;
    uint8_t c2_i = anim ? (anim->color2_idx & 3u) : 1u;
    rp.col1_r = k_siri_palette[c1_i][0]; rp.col1_g = k_siri_palette[c1_i][1]; rp.col1_b = k_siri_palette[c1_i][2];
    rp.col2_r = k_siri_palette[c2_i][0]; rp.col2_g = k_siri_palette[c2_i][1]; rp.col2_b = k_siri_palette[c2_i][2];

    rp.amp1 = (14.5f + 1.8f * sinf(phase * 1.4f)) * bloom;
    rp.amp2 = (12.0f + 1.4f * cosf(phase * 1.3f)) * turn_bloom;

    if (has_wake) {
        rp.cb1 = cosf(phase * 1.2f + 0.5f);  rp.sb1 = sinf(phase * 1.2f + 0.5f);
        rp.cb2 = cosf(-phase * 1.8f + 1.5f); rp.sb2 = sinf(-phase * 1.8f + 1.5f);
        rp.co1 = cosf(phase * 1.0f + 2.5f);  rp.so1 = sinf(phase * 1.0f + 2.5f);
        rp.co2 = cosf(phase * 1.6f + 0.9f);  rp.so2 = sinf(phase * 1.6f + 0.9f);
        rp.co3 = cosf(-phase * 1.4f + 3.8f); rp.so3 = sinf(-phase * 1.4f + 3.8f);
        rp.cp1 = cosf(-phase * 1.1f + 4.4f); rp.sp1 = sinf(-phase * 1.1f + 4.4f);
        rp.cp2 = cosf(phase * 1.7f + 2.8f);  rp.sp2 = sinf(phase * 1.7f + 2.8f);
        rp.cw2 = cosf(phase * 1.3f + 1.1f);  rp.sw2 = sinf(phase * 1.3f + 1.1f);
    }

    float max_out = maxf(maxf(rp.amp1, rp.amp2) + 8.5f, has_wake ? (7.0f * wake_env + 12.0f) : 4.5f);
    float outer_r = rp.R + max_out;
    float inner_r = pressed ? 0.0f : maxf(0.0f, rp.R - (has_wake ? (7.0f * wake_env + 10.0f) : 4.5f));
    rp.outer_r2 = outer_r * outer_r;
    rp.inner_r2 = inner_r * inner_r;

    const float cx = (float)canvas_w * 0.5f;
    const float cy = (float)canvas_h * 0.5f;
    int y0 = (int)floorf(cy - outer_r); if (y0 < 0) y0 = 0;
    int y1 = (int)ceilf(cy + outer_r);  if (y1 >= canvas_h) y1 = canvas_h - 1;

    if (y0 > 0) memset(buf, 0, (size_t)stride_bytes * (size_t)y0);
    if (y1 + 1 < canvas_h) {
        memset(buf + (size_t)(y1 + 1) * (size_t)stride_bytes, 0,
               (size_t)stride_bytes * (size_t)(canvas_h - 1 - y1));
    }

    for (int py = y0; py <= y1; py++) {
        uint32_t *row = (uint32_t *)(buf + (size_t)py * (size_t)stride_bytes);
        float dy = ((float)py + 0.5f) - cy;
        float dy2 = dy * dy;
        float span = sqrtf(maxf(0.0f, rp.outer_r2 - dy2));
        int rx0 = (int)floorf(cx - span); if (rx0 < 0) rx0 = 0;
        int rx1 = (int)ceilf(cx + span);  if (rx1 >= canvas_w) rx1 = canvas_w - 1;

        if (rx0 > rx1) {
            memset(row, 0, (size_t)canvas_w * 4u);
            continue;
        }
        if (rx0 > 0) memset(row, 0, (size_t)rx0 * 4u);
        if (rx1 + 1 < canvas_w) memset(row + rx1 + 1, 0, (size_t)(canvas_w - 1 - rx1) * 4u);

        int px = rx0;
#if CURSOR_HAVE_NEON
        int neon_end = px + ((rx1 - px + 1) & ~3) - 1;
        if (neon_end >= px) {
            render_ring_span_neon(row, px, neon_end, dy, cx, &rp, has_w1, has_w2, has_wake, pressed);
            px = neon_end + 1;
        }
#endif
        for (; px <= rx1; px++) {
            float dx = ((float)px + 0.5f) - cx;
            row[px] = render_ring_pixel_scalar(dx, dy, dy2, &rp, has_w1, has_w2, has_wake, pressed);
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
 *
 * MU1316 composition contract (why the first, unmanaged version was invisible):
 *  - graphics_MMX2.conf: Screen display 4 = 1024x480 central MMI (default-display),
 *    display 1 = 1440x542 cluster.  (displaymanager.json "id 4 = Cluster Display"
 *    is the DisplayManager's own logical numbering, a different namespace.)
 *  - The DisplayManager is the Screen window manager.  It only composites windows
 *    that registered with it (screen_manage_window into its group) under a numeric
 *    SCREEN_PROPERTY_ID_STRING = displayable id, and only while the ACTIVE display
 *    context lists that id.  Stock CarPlay video is displayable 59 in main context
 *    78; our cluster renderers are 98/99 in contexts 80..82 (common/cluster_surface.c).
 *  - A plain application window with its own POSITION/ZORDER/VISIBLE is created
 *    successfully and then never shown: nothing lists it in a context.
 *
 * So the cursor is ONE full-screen managed displayable (97), listed in main context
 * 78 = {16, 97, 59} by DisplayManagerMIB2High.  Window geometry belongs to the
 * DisplayManager, so the sprite is positioned by blitting it into the 1024x480
 * buffer and posting only the damaged rectangle; hide = post a transparent frame.
 * The overlay reports ready (EVT_CURSOR_READY=1) only once the DisplayManager has
 * stamped SCREEN_PROPERTY_MANAGER_STRING on the window, i.e. really adopted it.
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
    int (*set_window_property_cv)(screen_window_t, int, int, const char *);
    int (*get_window_property_pv)(screen_window_t, int, void **);
    int (*get_window_property_cv)(screen_window_t, int, int, char *);
    int (*manage_window)(screen_window_t, const char *);
    int (*create_window_buffers)(screen_window_t, int);
    int (*get_buffer_property_pv)(screen_buffer_t, int, void **);
    int (*get_buffer_property_iv)(screen_buffer_t, int, int *);
    int (*post_window)(screen_window_t, screen_buffer_t, int, const int *, int);
    int (*flush_context)(screen_context_t, int);
} screen_api_t;

typedef struct { int x, y, w, h; } cursor_rect_t;   /* w == 0: empty */

typedef struct {
    screen_buffer_t buf;
    cursor_rect_t   drawn;    /* sprite pixels currently left in this buffer */
    bool            used;
} cursor_buf_slot_t;

static screen_api_t     g_scr;
static void            *g_scr_lib = NULL;
static screen_context_t g_ctx = NULL;
static screen_window_t  g_win = NULL;
static screen_display_t g_display = NULL;   /* Screen display 4, NULL = Screen default */

static pthread_mutex_t  g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t   g_cond = PTHREAD_COND_INITIALIZER;
static bool             g_cond_init = false;
static bool             g_cond_mono = false;
static pthread_t        g_tid;
static bool             g_thread_created = false;
static bool             g_stop = false;
static bool             g_ready = false;      /* adopted by the DisplayManager */
static bool             g_probe_req = false;  /* 1 Hz adoption / disown probe */

static cursor_state_t   g_pending;
static uint32_t         g_pending_gen = 0;
static uint64_t         g_last_cmd_ms = 0;

/* Overlay-thread-only presentation state. */
static cursor_buf_slot_t g_slots[2];
static int               g_slot_next = 0;
static cursor_rect_t     g_shown;             /* sprite rect of the last posted frame */
static bool              g_win_visible = false;
static uint8_t           g_sprite[CURSOR_CANVAS_W * CURSOR_CANVAS_H * 4];
static cursor_rect_t     g_sprite_box = { 0, 0, CURSOR_CANVAS_W, CURSOR_CANVAS_H };

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static void set_window_visible(bool vis) {
    if (!g_win || !g_ctx || g_win_visible == vis) return;
    int v = vis ? 1 : 0;
    if (g_scr.set_window_property_iv(g_win, SCREEN_PROPERTY_VISIBLE, &v) == 0) {
        g_win_visible = vis;
        (void)g_scr.flush_context(g_ctx, 0);
    }
}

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
    LOAD_SYM(set_window_property_cv,  "screen_set_window_property_cv");
    LOAD_SYM(get_window_property_pv,  "screen_get_window_property_pv");
    LOAD_SYM(get_window_property_cv,  "screen_get_window_property_cv");
    LOAD_SYM(manage_window,           "screen_manage_window");
    LOAD_SYM(create_window_buffers,   "screen_create_window_buffers");
    LOAD_SYM(get_buffer_property_pv,  "screen_get_buffer_property_pv");
    LOAD_SYM(get_buffer_property_iv,  "screen_get_buffer_property_iv");
    LOAD_SYM(post_window,             "screen_post_window");
    LOAD_SYM(flush_context,           "screen_flush_context");
#undef LOAD_SYM
    return true;
#endif
}

static void reset_present_state(void) {
    memset(g_slots, 0, sizeof(g_slots));
    g_slot_next = 0;
    memset(&g_shown, 0, sizeof(g_shown));
}

/* Screen context + the central-display handle.  Created once per hook lifetime. */
static bool open_screen_context(void) {
    if (g_scr.create_context(&g_ctx, SCREEN_APPLICATION_CONTEXT) != 0 || !g_ctx) {
        g_ctx = NULL;
        return false;
    }
    g_display = NULL;
    int count = 0;
    screen_display_t displays[8];
    memset(displays, 0, sizeof(displays));
    if (g_scr.get_context_property_iv(g_ctx, SCREEN_PROPERTY_DISPLAY_COUNT, &count) == 0
            && count > 0 && count <= 8
            && g_scr.get_context_property_pv(g_ctx, SCREEN_PROPERTY_DISPLAYS, (void **)displays) == 0) {
        for (int i = 0; i < count; i++) {
            int id = -1;
            if (g_scr.get_display_property_iv(displays[i], SCREEN_PROPERTY_ID, &id) == 0
                    && id == CURSOR_DISPLAY_ID) {
                g_display = displays[i];
                break;
            }
        }
    }
    /* Display 4 is also winmgr default-display on MU1316, so a missing handle is
     * not fatal: the window then lands on the Screen default display. */
    return true;
}

/* One full-screen managed window, same recipe and order as common/cluster_surface.c. */
static bool open_managed_window(void) {
    char idstr[16];
    int size[2] = { CURSOR_SCREEN_W, CURSOR_SCREEN_H };
    int fmt     = SCREEN_FORMAT_RGBA8888;
    int usage   = SCREEN_USAGE_WRITE;
    int transp  = SCREEN_TRANSPARENCY_SOURCE_OVER;
    int visible = 1;

    reset_present_state();
    if (g_scr.create_window(&g_win, g_ctx) != 0 || !g_win) {
        g_win = NULL;
        return false;
    }
    snprintf(idstr, sizeof(idstr), "%d", CURSOR_DISPLAYABLE_ID);
    if (g_scr.set_window_property_cv(g_win, SCREEN_PROPERTY_ID_STRING, (int)strlen(idstr), idstr) != 0) goto fail;
    if (g_display
            && g_scr.set_window_property_pv(g_win, SCREEN_PROPERTY_DISPLAY, (void **)&g_display) != 0) goto fail;
    if (g_scr.set_window_property_iv(g_win, SCREEN_PROPERTY_VISIBLE, &visible) != 0) goto fail;
    if (g_scr.set_window_property_iv(g_win, SCREEN_PROPERTY_FORMAT, &fmt) != 0) goto fail;
    if (g_scr.set_window_property_iv(g_win, SCREEN_PROPERTY_USAGE, &usage) != 0) goto fail;
    if (g_scr.set_window_property_iv(g_win, SCREEN_PROPERTY_SIZE, size) != 0) goto fail;
    if (g_scr.set_window_property_iv(g_win, SCREEN_PROPERTY_BUFFER_SIZE, size) != 0) goto fail;
    if (g_scr.set_window_property_iv(g_win, SCREEN_PROPERTY_TRANSPARENCY, &transp) != 0) goto fail;
    /* Omit SCREEN_PROPERTY_ALPHA_MODE (no WIN_FLAG_PREMULTIPLIED) to match stock HMI 16 and
     * maneuver_render 98 on Display 4 so MDP4 popup alpha compositing stays intact. */
    /* Managed-client handshake: the DisplayManager binds us to displayable 97. */
    if (g_scr.manage_window(g_win, CURSOR_MANAGE_GROUP) != 0) goto fail;
    if (g_scr.create_window_buffers(g_win, 2) != 0) goto fail;
    g_win_visible = true;
#ifndef CURSOR_OVERLAY_TESTING
    cursor_magnet_ignore_window(g_win);
#endif
    (void)g_scr.flush_context(g_ctx, 0);
    return true;

fail:
#ifndef CURSOR_OVERLAY_TESTING
    cursor_magnet_ignore_window(NULL);
#endif
    g_win_visible = false;
    g_scr.destroy_window(g_win);
    g_win = NULL;
    return false;
}

static cursor_rect_t rect_union(cursor_rect_t a, cursor_rect_t b) {
    if (a.w <= 0 || a.h <= 0) return b;
    if (b.w <= 0 || b.h <= 0) return a;
    int x0 = a.x < b.x ? a.x : b.x;
    int y0 = a.y < b.y ? a.y : b.y;
    int x1 = (a.x + a.w) > (b.x + b.w) ? (a.x + a.w) : (b.x + b.w);
    int y1 = (a.y + a.h) > (b.y + b.h) ? (a.y + a.h) : (b.y + b.h);
    cursor_rect_t r = { x0, y0, x1 - x0, y1 - y0 };
    return r;
}

/* Copy only the active tight bounding box of the cached sprite (5-17x less
 * uncached Screen framebuffer bandwidth than copying full 256x176!), centred on
 * (cx, cy) and clipped to the screen.  alpha < 255 scales premultiplied pixels. */
static cursor_rect_t blit_sprite(uint8_t *pixels, int stride, int cx, int cy, int alpha) {
    cursor_rect_t r = { 0, 0, 0, 0 };
    int bx0 = g_sprite_box.x, by0 = g_sprite_box.y;
    int bx1 = bx0 + g_sprite_box.w, by1 = by0 + g_sprite_box.h;
    if (bx0 < 0) bx0 = 0;
    if (by0 < 0) by0 = 0;
    if (bx1 > CURSOR_CANVAS_W) bx1 = CURSOR_CANVAS_W;
    if (by1 > CURSOR_CANVAS_H) by1 = CURSOR_CANVAS_H;
    if (bx1 <= bx0 || by1 <= by0) { bx0 = 0; by0 = 0; bx1 = CURSOR_CANVAS_W; by1 = CURSOR_CANVAS_H; }

    int origin_x = cx - CURSOR_CANVAS_W / 2;
    int origin_y = cy - CURSOR_CANVAS_H / 2;
    int x0 = origin_x + bx0; if (x0 < 0) x0 = 0;
    int y0 = origin_y + by0; if (y0 < 0) y0 = 0;
    int x1 = origin_x + bx1; if (x1 > CURSOR_SCREEN_W) x1 = CURSOR_SCREEN_W;
    int y1 = origin_y + by1; if (y1 > CURSOR_SCREEN_H) y1 = CURSOR_SCREEN_H;
    if (x1 <= x0 || y1 <= y0) return r;

    const uint32_t a = (uint32_t)(alpha < 0 ? 0 : (alpha > 255 ? 255 : alpha));
    for (int y = y0; y < y1; y++) {
        const uint8_t *src = g_sprite + ((size_t)(y - origin_y) * CURSOR_CANVAS_W + (size_t)(x0 - origin_x)) * 4u;
        uint8_t *dst = pixels + (size_t)y * (size_t)stride + (size_t)x0 * 4u;
        size_t n = (size_t)(x1 - x0) * 4u;
        if (a == 255u) {
            memcpy(dst, src, n);
        } else {
            for (size_t i = 0; i < n; i += 4u) {
                uint32_t sa = ((uint32_t)src[i + 3u] * a + 127u) / 255u;
                if (sa == 0u) {
                    dst[i] = 0u; dst[i + 1u] = 0u; dst[i + 2u] = 0u; dst[i + 3u] = 0u;
                } else {
                    dst[i]      = src[i];
                    dst[i + 1u] = src[i + 1u];
                    dst[i + 2u] = src[i + 2u];
                    dst[i + 3u] = (uint8_t)sa;
                }
            }
        }
    }
    r.x = x0; r.y = y0; r.w = x1 - x0; r.h = y1 - y0;
    return r;
}

/* Draw (show == true) or clear the sprite in the next render buffer and post the
 * damaged rectangle.  Each of the two buffers remembers what was left in it. */
static bool present_frame(bool show, int cx, int cy, int alpha) {
    screen_buffer_t buffers[2] = { NULL, NULL };
    uint8_t *pixels = NULL;
    int stride = 0;
    if (!g_win) return false;
    if (g_scr.get_window_property_pv(g_win, SCREEN_PROPERTY_RENDER_BUFFERS, (void **)buffers) != 0
            || buffers[0] == NULL
            || g_scr.get_buffer_property_pv(buffers[0], SCREEN_PROPERTY_POINTER, (void **)&pixels) != 0
            || pixels == NULL
            || g_scr.get_buffer_property_iv(buffers[0], SCREEN_PROPERTY_STRIDE, &stride) != 0
            || stride < CURSOR_SCREEN_W * 4) {
        return false;
    }

    cursor_buf_slot_t *slot = NULL;
    for (int i = 0; i < 2; i++) {
        if (g_slots[i].used && g_slots[i].buf == buffers[0]) { slot = &g_slots[i]; break; }
    }
    bool fresh = false;
    if (!slot) {
        /* First use of this buffer: Screen hands out uninitialised memory. */
        slot = &g_slots[g_slot_next];
        g_slot_next ^= 1;
        slot->buf = buffers[0];
        slot->used = true;
        memset(&slot->drawn, 0, sizeof(slot->drawn));
        memset(pixels, 0, (size_t)stride * (size_t)CURSOR_SCREEN_H);
        fresh = true;
    } else if (slot->drawn.w > 0) {
        for (int y = slot->drawn.y; y < slot->drawn.y + slot->drawn.h; y++) {
            memset(pixels + (size_t)y * (size_t)stride + (size_t)slot->drawn.x * 4u, 0,
                   (size_t)slot->drawn.w * 4u);
        }
        memset(&slot->drawn, 0, sizeof(slot->drawn));
    }

    if (show) slot->drawn = blit_sprite(pixels, stride, cx, cy, alpha);

    cursor_rect_t dirty = rect_union(g_shown, slot->drawn);
    if (fresh || dirty.w <= 0) {
        dirty.x = 0; dirty.y = 0; dirty.w = CURSOR_SCREEN_W; dirty.h = CURSOR_SCREEN_H;
    }
    int rect[4] = { dirty.x, dirty.y, dirty.x + dirty.w, dirty.y + dirty.h };
    if (g_scr.post_window(g_win, buffers[0], 1, rect, 0) != 0) return false;
    g_shown = slot->drawn;
    g_scr.flush_context(g_ctx, 0);
    return true;
}

static bool apply_state(const cursor_state_t *st, bool new_cmd, uint64_t now,
                        cursor_state_t *last, bool *have_last,
                        bool *last_visible, int *last_pos, int *last_alpha,
                        cursor_anim_t *anim, float *vel_x, float *vel_y,
                        float *wake_t, uint64_t *last_anim_ms,
                        uint64_t *last_pos_ms, uint64_t *last_turn_ms,
                        int *prev_x, int *prev_y,
                        float *disp_x, float *disp_y) {
    bool want_vis = (st->flags & CURSOR_FLAG_VISIBLE) != 0 && st->alpha > 0;
#ifndef CURSOR_OVERLAY_TESTING
    if (want_vis != *last_visible) cursor_magnet_set_active(want_vis);
#endif
    if (!want_vis) {
        if (*last_visible) {
            (void)present_frame(false, 0, 0, 0);
            set_window_visible(false);
            *last_visible = false;
        } else if (g_win_visible) {
            set_window_visible(false);
        }
        *vel_x = 0.0f; *vel_y = 0.0f;
        anim->bloom = 0.0f;
        anim->turn_bloom = 0.0f;
        anim->wake_env = 0.0f;
        *wake_t = 0.0f;
        return false;
    }

    float dt = (*last_anim_ms == 0u || now <= *last_anim_ms)
        ? 0.016f
        : clampf((float)(now - *last_anim_ms) * 0.001f, 0.004f, 0.080f);
    *last_anim_ms = now;

    float prev_bloom = anim->bloom;
    float prev_turn  = anim->turn_bloom;
    float prev_wake  = anim->wake_env;

    if (!*last_visible) {
        *prev_x = (int)st->x;
        *prev_y = (int)st->y;
        *disp_x = (float)st->x;
        *disp_y = (float)st->y;
        *last_pos_ms = now;
        *vel_x = 0.0f; *vel_y = 0.0f;
        anim->bloom = 0.0f;
        anim->turn_bloom = 0.0f;
        /* Crisp ~260 ms Variant 2 glowing strands wake resolving into white ring! */
        *wake_t = 0.01f;
    } else if (new_cmd && ((int)st->x != *prev_x || (int)st->y != *prev_y)) {
        /* Measure velocity over TRUE position-report interval (fixes jitter from 16ms anim ticks). */
        float cmd_dt = (*last_pos_ms == 0u || now <= *last_pos_ms)
            ? 0.016f
            : clampf((float)(now - *last_pos_ms) * 0.001f, 0.006f, 0.120f);
        *last_pos_ms = now;
        float dx = (float)((int)st->x - *prev_x);
        float dy = (float)((int)st->y - *prev_y);
        *prev_x = (int)st->x;
        *prev_y = (int)st->y;
        float ivx = dx / cmd_dt;
        float ivy = dy / cmd_dt;
        *vel_x = 0.55f * ivx + 0.45f * (*vel_x);
        *vel_y = 0.55f * ivy + 0.45f * (*vel_y);
    } else {
        float decay = 1.0f - clampf(dt * 10.0f, 0.0f, 0.85f);
        *vel_x *= decay;
        *vel_y *= decay;
    }

    /* Advance ~260 ms Variant 2 wake strands converging cleanly into white ring. */
    if (*wake_t > 0.0f) {
        *wake_t += dt * 3.85f;
        if (*wake_t >= 1.0f) {
            *wake_t = 0.0f;
            anim->wake_env = 0.0f;
        } else {
            float rise = smoothstepf(0.0f, 0.18f, *wake_t);
            float fall = 1.0f - smoothstepf(0.28f, 1.0f, *wake_t);
            anim->wake_env = rise * fall;
        }
    } else {
        anim->wake_env = 0.0f;
    }

    float speed = sqrtf((*vel_x) * (*vel_x) + (*vel_y) * (*vel_y));
    float target_bloom = ((st->flags & (CURSOR_FLAG_PRESSED | CURSOR_FLAG_MORPHED)) != 0)
        ? 0.0f
        : smoothstepf(50.0f, 820.0f, speed);

    /* Deliberate turn detection (>45 deg, 180 ms cooldown -> road-bump immune on 44 mm B9 wheel). */
    if (speed > 130.0f) {
        float nx = (*vel_x) / speed;
        float ny = (*vel_y) / speed;
        float dot = nx * anim->dir_x + ny * anim->dir_y;
        bool cooldown_ok = (*last_turn_ms == 0u) || (now >= *last_turn_ms && (now - *last_turn_ms) >= 180u);
        if (anim->bloom > 0.30f && dot < 0.70f && cooldown_ok) {
            anim->dir2_x     = anim->dir_x;
            anim->dir2_y     = anim->dir_y;
            anim->color2_idx = anim->color_idx;
            /* Brief soft residual (~45% strength) so turn feels like one continuous gesture */
            anim->turn_bloom = maxf(anim->turn_bloom, anim->bloom * 0.45f);
            anim->color_idx  = (uint8_t)((anim->color_idx + 1u) & 3u);
            anim->dir_x      = nx;
            anim->dir_y      = ny;
            *last_turn_ms    = now;
        } else {
            float sl = clampf(dt * 18.0f, 0.0f, 1.0f);
            float rx = anim->dir_x + (nx - anim->dir_x) * sl;
            float ry = anim->dir_y + (ny - anim->dir_y) * sl;
            float rlen = sqrtf(rx * rx + ry * ry);
            if (rlen > 0.001f) { anim->dir_x = rx / rlen; anim->dir_y = ry / rlen; }
        }
    }

    float rate = (target_bloom > anim->bloom) ? 20.0f : 11.0f;
    anim->bloom += (target_bloom - anim->bloom) * clampf(dt * rate, 0.0f, 1.0f);
    if (anim->bloom < 0.012f && target_bloom < 0.012f) anim->bloom = 0.0f;

    /* Outgoing turn residual disappears cleanly within ~130 ms */
    if (anim->turn_bloom > 0.0f) {
        anim->turn_bloom *= (1.0f - clampf(dt * 11.0f, 0.0f, 0.85f));
        if (anim->turn_bloom < 0.015f) anim->turn_bloom = 0.0f;
    }

    if (anim->bloom > 0.012f || anim->turn_bloom > 0.012f || anim->wake_env > 0.012f) {
        anim->phase += dt * (4.5f + 5.0f * maxf(anim->bloom, anim->wake_env));
        if (anim->phase > 628.3185f) anim->phase -= 628.3185f;
    }

    bool animating = (anim->bloom > 0.012f) || (prev_bloom > 0.012f)
                  || (anim->turn_bloom > 0.012f) || (prev_turn > 0.012f)
                  || (anim->wake_env > 0.012f) || (prev_wake > 0.012f);
    bool redraw = shape_differs(st, last, *have_last) || animating;
    uint64_t t_r0 = 0, t_r1 = 0, t_p0 = 0, t_p1 = 0;
    if (redraw) {
        if (log_verbose()) t_r0 = now_us();
        cursor_overlay_render_rgba_anim(g_sprite, CURSOR_CANVAS_W * 4,
                                        CURSOR_CANVAS_W, CURSOR_CANVAS_H, st, anim);
        /* Compute tight sprite box to minimize uncached Screen framebuffer blits. */
        bool is_morph = (st->flags & CURSOR_FLAG_MORPHED) != 0 && st->morph_w >= 32 && st->morph_h >= 32;
        if (is_morph) {
            int hw = ((int)st->morph_w / 2) + 8;
            int hh = ((int)st->morph_h / 2) + 8;
            int x0 = CURSOR_CANVAS_W / 2 - hw; if (x0 < 0) x0 = 0;
            int y0 = CURSOR_CANVAS_H / 2 - hh; if (y0 < 0) y0 = 0;
            int x1 = CURSOR_CANVAS_W / 2 + hw; if (x1 > CURSOR_CANVAS_W) x1 = CURSOR_CANVAS_W;
            int y1 = CURSOR_CANVAS_H / 2 + hh; if (y1 > CURSOR_CANVAS_H) y1 = CURSOR_CANVAS_H;
            g_sprite_box.x = x0; g_sprite_box.y = y0; g_sprite_box.w = x1 - x0; g_sprite_box.h = y1 - y0;
        } else {
            int rad = (anim->bloom > 0.015f || anim->turn_bloom > 0.015f || anim->wake_env > 0.015f) ? 48 : 28;
            g_sprite_box.x = CURSOR_CANVAS_W / 2 - rad;
            g_sprite_box.y = CURSOR_CANVAS_H / 2 - rad;
            g_sprite_box.w = rad * 2;
            g_sprite_box.h = rad * 2;
        }
        if (log_verbose()) t_r1 = now_us();
        *last = *st;
        *have_last = true;
    }

    /* Smooth 60 Hz visual glide between 25-33 Hz touchpad samples and magnet snaps
     * (purely visual — presses snap immediately so clicks never lag). */
    bool gliding = false;
    float tgt_x = (float)st->x;
    float tgt_y = (float)st->y;
    if (!*last_visible || (st->flags & CURSOR_FLAG_PRESSED) != 0) {
        *disp_x = tgt_x;
        *disp_y = tgt_y;
    } else {
        float ex = tgt_x - *disp_x;
        float ey = tgt_y - *disp_y;
        float e2 = ex * ex + ey * ey;
        if (e2 <= 0.64f) {
            *disp_x = tgt_x;
            *disp_y = tgt_y;
        } else {
            /* 30/s follow for crisp pointer tracking, 20/s for iPadOS-like magnet flight. */
            float k = ((st->flags & CURSOR_FLAG_MORPHED) != 0) ? 20.0f : 30.0f;
            float kd = k * dt;
            float s = clampf(1.0f - 1.0f / (1.0f + kd + 0.5f * kd * kd), 0.18f, 1.0f);
            *disp_x += ex * s;
            *disp_y += ey * s;
            float rx = tgt_x - *disp_x;
            float ry = tgt_y - *disp_y;
            if (rx * rx + ry * ry <= 0.64f) {
                *disp_x = tgt_x;
                *disp_y = tgt_y;
            } else {
                gliding = true;
            }
        }
    }

    int px_i = (int)(*disp_x + 0.5f);
    int py_i = (int)(*disp_y + 0.5f);
    if (px_i < 0) px_i = 0; else if (px_i >= CURSOR_SCREEN_W) px_i = CURSOR_SCREEN_W - 1;
    if (py_i < 0) py_i = 0; else if (py_i >= CURSOR_SCREEN_H) py_i = CURSOR_SCREEN_H - 1;
    int pos[2] = { px_i, py_i };
    int alpha = (int)st->alpha;
    if (redraw || !*last_visible || pos[0] != last_pos[0] || pos[1] != last_pos[1]
            || alpha != *last_alpha) {
        if (log_verbose()) t_p0 = now_us();
        if (present_frame(true, pos[0], pos[1], alpha)) {
            set_window_visible(true);
            last_pos[0] = pos[0];
            last_pos[1] = pos[1];
            *last_alpha = alpha;
            *last_visible = true;
        }
        if (log_verbose()) {
            t_p1 = now_us();
            static uint64_t s_perf_last_ms = 0;
            static uint32_t s_frames = 0, s_max_r = 0, s_max_p = 0;
            uint32_t ru = (uint32_t)(t_r1 - t_r0);
            uint32_t pu = (uint32_t)(t_p1 - t_p0);
            s_frames++;
            if (ru > s_max_r) s_max_r = ru;
            if (pu > s_max_p) s_max_p = pu;
            if (now >= s_perf_last_ms + 2000u) {
                LOG_INFO(LOG_MODULE, "cursor perf: frames=%u max_render=%uus max_present=%uus box=%dx%d",
                         s_frames, s_max_r, s_max_p, g_sprite_box.w, g_sprite_box.h);
                s_perf_last_ms = now; s_frames = 0; s_max_r = 0; s_max_p = 0;
            }
        }
    }
    return gliding || (anim->bloom > 0.012f) || (anim->turn_bloom > 0.012f) || (*wake_t > 0.0f);
}

/* Adoption / disown probe (overlay thread).  Returns the new adopted state.
 * *recreated is set when the window had to be rebuilt. */
static bool probe_window(bool adopted, bool *recreated) {
    char mgr[64];
    *recreated = false;
    if (g_win) {
        memset(mgr, 0, sizeof(mgr));
        errno = 0;
        int rc = g_scr.get_window_property_cv(g_win, SCREEN_PROPERTY_MANAGER_STRING,
                                              (int)sizeof(mgr) - 1, mgr);
        int e = errno;
        if (rc == 0 && strcmp(mgr, CURSOR_MANAGER_STRING) == 0) return true;
        bool invalid = (rc != 0) && (e == ENOENT || e == EBADF || e == EINVAL);
        /* Not (yet) adopted and the window is still valid: keep waiting. */
        if (!adopted && !invalid) return false;
        LOG_WARN(LOG_MODULE, "displayable %d %s (manager='%s' errno=%d); rebuilding window",
                 CURSOR_DISPLAYABLE_ID, invalid ? "window invalidated" : "disowned by DisplayManager",
                 mgr, e);
#ifndef CURSOR_OVERLAY_TESTING
        cursor_magnet_ignore_window(NULL);
#endif
        g_win_visible = false;
        g_scr.destroy_window(g_win);
        g_win = NULL;
    }
    *recreated = true;
    if (!open_managed_window()) {
        LOG_WARN(LOG_MODULE, "displayable %d window rebuild failed; retrying", CURSOR_DISPLAYABLE_ID);
    }
    return false;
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

    cursor_anim_t anim;
    memset(&anim, 0, sizeof(anim));
    anim.dir_x = 1.0f;
    anim.dir2_x = -1.0f;
    float vel_x = 0.0f, vel_y = 0.0f;
    float wake_t = 0.0f;
    uint64_t last_anim_ms = 0, last_pos_ms = 0, last_turn_ms = 0;
    int prev_x = 512, prev_y = 240;
    float disp_x = 512.0f, disp_y = 240.0f;
    bool keep_animating = false;
    bool adopted = false;
    int  fast_probes = CURSOR_ADOPT_FAST_PROBES;

    for (;;) {
        cursor_state_t st;
        bool new_cmd = false;
        bool probe = false;
        pthread_mutex_lock(&g_lock);
        while (!g_stop && g_pending_gen == seen_gen && !g_probe_req) {
            bool anim_wait = keep_animating && adopted;
            if (!anim_wait && (adopted || fast_probes <= 0)) {
                pthread_cond_wait(&g_cond, &g_lock);
            } else {
                /* 60 Hz animation tick, or the short adoption poll right after
                 * (re)creating the window (then the 1 Hz bus tick takes over). */
                long wait_ms = anim_wait ? (long)CURSOR_ANIM_DT_MS : (long)CURSOR_ADOPT_POLL_MS;
                struct timespec ts;
                clock_gettime(g_cond_mono ? CLOCK_MONOTONIC : CLOCK_REALTIME, &ts);
                ts.tv_nsec += wait_ms * 1000000L;
                if (ts.tv_nsec >= 1000000000L) {
                    ts.tv_sec += 1;
                    ts.tv_nsec -= 1000000000L;
                }
                int rc = pthread_cond_timedwait(&g_cond, &g_lock, &ts);
                if (rc == ETIMEDOUT) {
                    if (!anim_wait) { fast_probes--; g_probe_req = true; }
                    break;
                }
            }
        }
        if (g_stop) {
            pthread_mutex_unlock(&g_lock);
            break;
        }
        probe = g_probe_req;
        g_probe_req = false;
        new_cmd = (g_pending_gen != seen_gen);
        st = g_pending;
        seen_gen = g_pending_gen;
        pthread_mutex_unlock(&g_lock);

        if (probe) {
            bool recreated = false;
            bool now_adopted = probe_window(adopted, &recreated);
            if (recreated) {
                have_last = false;
                last_visible = false;
                keep_animating = false;
                fast_probes = CURSOR_ADOPT_FAST_PROBES;
#ifndef CURSOR_OVERLAY_TESTING
                cursor_magnet_set_active(false);
#endif
            }
            if (now_adopted != adopted) {
                adopted = now_adopted;
                pthread_mutex_lock(&g_lock);
                g_ready = adopted;
                if (!adopted) {
                    memset(&g_pending, 0, sizeof(g_pending));
                    g_pending_gen++;
                }
                pthread_mutex_unlock(&g_lock);
                if (adopted) {
                    /* Give the DisplayManager one transparent buffer, then immediately hide
                     * the window (VISIBLE=0) so Display 4 returns to stock 2-layer hardware
                     * blending (preserving volume/climate/PDC popup translucency) until the
                     * user actually touches the pad. */
                    (void)present_frame(false, 0, 0, 0);
                    set_window_visible(false);
                    LOG_INFO(LOG_MODULE, "displayable %d adopted by DisplayManager; native cursor ready",
                             CURSOR_DISPLAYABLE_ID);
                }
                publish_ready(adopted);
            } else if (!adopted && fast_probes == 0) {
                fast_probes = -1;
                LOG_WARN(LOG_MODULE, "displayable %d not adopted by DisplayManager yet; touchpad stays on DPAD",
                         CURSOR_DISPLAYABLE_ID);
            }
        }
        if (!adopted || !g_win) {
            keep_animating = false;
            continue;
        }

        keep_animating = apply_state(&st, new_cmd, now_ms(), &last, &have_last,
                                     &last_visible, last_pos, &last_alpha,
                                     &anim, &vel_x, &vel_y, &wake_t,
                                     &last_anim_ms, &last_pos_ms, &last_turn_ms,
                                     &prev_x, &prev_y, &disp_x, &disp_y);
    }

    if (g_win && g_ctx) {
        if (last_visible) (void)present_frame(false, 0, 0, 0);
        set_window_visible(false);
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
    if (x >= CURSOR_SCREEN_W) x = CURSOR_SCREEN_W - 1;
    if (y >= CURSOR_SCREEN_H) y = CURSOR_SCREEN_H - 1;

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
#ifndef CURSOR_OVERLAY_TESTING
    if ((p[0] & CURSOR_FLAG_VISIBLE) != 0) {
        cursor_magnet_set_rhd((p[0] & 0x10u) != 0);
    }
#endif
}

void cursor_overlay_tick(void) {
    pthread_mutex_lock(&g_lock);
    if (g_ready && (g_pending.flags & CURSOR_FLAG_VISIBLE) != 0) {
        uint64_t now = now_ms();
        if (now >= g_last_cmd_ms && (now - g_last_cmd_ms) > CURSOR_WATCHDOG_MS) {
            g_pending.flags = 0;
            g_pending.alpha = 0;
            g_pending_gen++;
        }
    }
    if (g_thread_created && !g_stop) {
        g_probe_req = true;   /* adoption / disown health check */
        pthread_cond_signal(&g_cond);
    }
    pthread_mutex_unlock(&g_lock);
}

static void overlay_init(void) {
    bus_set_sticky(EVT_CURSOR_READY, true);
    bus_on(CMD_CURSOR_STATE, on_cursor_state, NULL);

    pthread_mutex_lock(&g_lock);
    if (!g_cond_init) {
        pthread_condattr_t cattr;
        pthread_condattr_init(&cattr);
        g_cond_mono = (pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC) == 0);
        pthread_cond_init(&g_cond, &cattr);
        pthread_condattr_destroy(&cattr);
        g_cond_init = true;
    }
    g_stop = false;
    g_pending_gen = 0;
    g_probe_req = false;
    memset(&g_pending, 0, sizeof(g_pending));
    g_ready = false;

    bool created = false;
    if (resolve_screen_api() && open_screen_context()) {
        if (open_managed_window() && pthread_create(&g_tid, NULL, overlay_thread, NULL) == 0) {
            g_thread_created = true;
            created = true;
        } else {
            if (g_win) { g_scr.destroy_window(g_win); g_win = NULL; }
            g_scr.destroy_context(g_ctx); g_ctx = NULL;
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (created) {
        LOG_INFO(LOG_MODULE, "managed cursor displayable %d created (%dx%d, Screen display %d%s); "
                 "waiting for DisplayManager adoption",
                 CURSOR_DISPLAYABLE_ID, CURSOR_SCREEN_W, CURSOR_SCREEN_H, CURSOR_DISPLAY_ID,
                 g_display ? "" : " not enumerated, using default");
    } else {
        LOG_WARN(LOG_MODULE, "native QNX Screen cursor unavailable; touchpad stays on DPAD");
    }
    /* Not ready until the DisplayManager adopts the window (overlay thread). */
    publish_ready(false);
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
#ifndef CURSOR_OVERLAY_TESTING
    cursor_magnet_ignore_window(NULL);
#endif
    g_win_visible = false;
    if (g_win) { g_scr.destroy_window(g_win); g_win = NULL; }
    if (g_ctx) { g_scr.destroy_context(g_ctx); g_ctx = NULL; }
    g_display = NULL;
    if (g_scr_lib) { dlclose(g_scr_lib); g_scr_lib = NULL; }
    pthread_mutex_unlock(&g_lock);
}

const hook_module_def_t cursor_overlay_module = {
    .name = "cursor-overlay",
    .priority = HOOK_PRIORITY_LOW,
    .on_init = overlay_init,
    .on_shutdown = overlay_shutdown,
};
