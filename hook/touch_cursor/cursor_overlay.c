/*
 * Native QNX Screen 60 Hz hardware-composited cursor overlay for MU1316
 * with circular Siri ring wave animations (ARMv7 NEON accelerated).
 *
 * Visual language (hollow ring-only, zero UI occlusion):
 * - Idle: crisp translucent-halo hollow white ring (`R = 18 px`, 0% CPU asleep).
 * - Wake-up & Knob Press: full 3-lobe circular Siri wave (Cobalt Blue, Rose Pink,
 *   Emerald Mint with additive cyan/violet/yellow/white intersections) running
 *   seamlessly around the closed ring without expanding outward.
 * - Steady movement: ONE single calm, sculpted chromatic Siri wave riding the
 *   leading edge of the ring along the pull vector (no noisy ripples).
 * - Direction change: smoothly shifts to a new Siri color while a 2nd wave fades
 *   out from the previous vector, briefly creating a glowing white overlap handoff.
 * - Morphed (magnetized button): rounded-rect iPadOS halo with subtle iridescent rim.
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
#endif

DEFINE_LOG_MODULE(CURSOR_OVL);

#define CURSOR_DISPLAY_ID     4
#define CURSOR_ZORDER         90
#define CURSOR_WATCHDOG_MS    4000u
#define CURSOR_ANIM_DT_MS     16u    /* ~60 Hz animation tick */

/* ============================================================
 * Fast math helpers (zero atan2f/sinf/cosf/expf/division per pixel!)
 * ============================================================ */
#define INV_AA_EDGE   0.66666669f  /* 1.0f / 1.5f */
#define INV_SHADOW_SP 0.22222222f  /* 1.0f / 4.5f */
#define INV_WAVE_EDGE 0.45454547f  /* 1.0f / 2.2f */
#define INV_AURA_EDGE 0.20000000f  /* 1.0f / 5.0f */

/* 4-color Siri motion palette cycled smoothly when changing movement vector */
static const float k_siri_palette[4][3] = {
    { 0.16f, 0.92f, 0.62f }, /* 0: Emerald Mint */
    { 0.20f, 0.44f, 1.00f }, /* 1: Electric Cobalt */
    { 0.96f, 0.22f, 0.52f }, /* 2: Rose Pink */
    { 0.68f, 0.36f, 1.00f }, /* 3: Electric Violet */
};

static inline float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float smoothstepf(float edge0, float edge1, float x) {
    float t = clampf((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static inline float smoothstep_inv(float edge0, float inv_span, float x) {
    float t = clampf((x - edge0) * inv_span, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static inline float sd_round_box(float px, float py, float bx, float by, float r) {
    float qx = fabsf(px) - (bx - r);
    float qy = fabsf(py) - (by - r);
    float ox = qx > 0.0f ? qx : 0.0f;
    float oy = qy > 0.0f ? qy : 0.0f;
    float outside = (ox > 0.0f && oy > 0.0f) ? sqrtf(ox * ox + oy * oy) : (ox + oy);
    float inside = fminf(fmaxf(qx, qy), 0.0f);
    return outside + inside - r;
}

static inline uint32_t pack_premul_rgba(float r, float g, float b, float a) {
    a = clampf(a, 0.0f, 1.0f);
    uint32_t a8 = (uint32_t)(a * 255.0f + 0.5f);
    uint32_t r8 = (uint32_t)(clampf(r, 0.0f, a) * 255.0f + 0.5f);
    uint32_t g8 = (uint32_t)(clampf(g, 0.0f, a) * 255.0f + 0.5f);
    uint32_t b8 = (uint32_t)(clampf(b, 0.0f, a) * 255.0f + 0.5f);
    return (a8 << 24) | (b8 << 16) | (g8 << 8) | r8;
}

typedef struct {
    float R;              /* Ring baseline radius */
    float ring_half_w;    /* Crisp white ring half-thickness */
    float bloom;          /* Primary single-wave intensity [0..1] */
    float turn_bloom;     /* Secondary turn-handoff wave intensity [0..1] */
    float burst;          /* Multi-wave wake/press burst intensity [0..1] */
    float dir_x, dir_y;   /* Primary pull direction */
    float dir2_x, dir2_y; /* Previous direction during vector change */
    float col1_r, col1_g, col1_b;
    float col2_r, col2_g, col2_b;
    float amp1, amp2;     /* Single/turn wave crest heights */
    float burst_amp;      /* Multi-wave burst crest height */
    /* Precomputed Chebyshev phase rotations for seamless 3-lobe circular Siri burst */
    float cb1, sb1, cb2, sb2, cb3, sb3;
    float cp1, sp1, cp2, sp2, cp3, sp3;
    float cg1, sg1, cg2, sg2, cg3, sg3;
    float inner_r2, outer_r2;
} ring_params_t;

#if CURSOR_HAVE_NEON
static inline float32x4_t neon_smoothstep_inv(float32x4_t edge0, float32x4_t inv_span,
                                              float32x4_t x, float32x4_t vzero,
                                              float32x4_t vone, float32x4_t vthree) {
    float32x4_t t = vminq_f32(vone, vmaxq_f32(vzero, vmulq_f32(vsubq_f32(x, edge0), inv_span)));
    return vmulq_f32(vmulq_f32(t, t), vsubq_f32(vthree, vaddq_f32(t, t)));
}

/* Fast ARMv7 NEON 23-bit inverse sqrt (1 Newton-Raphson step). */
static inline float32x4_t neon_rsqrt(float32x4_t x) {
    float32x4_t r = vrsqrteq_f32(x);
    return vmulq_f32(r, vrsqrtsq_f32(vmulq_f32(x, r), r));
}

/* 4-pixel-wide ARMv7 NEON circular Siri ring shader (zero trig, zero division!). */
static inline void render_ring_span_neon(uint32_t *row, int x_start, int x_end,
                                         float dy, float cx, const ring_params_t *rp,
                                         bool has_w1, bool has_w2, bool has_burst) {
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
    const float32x4_t v_iwe  = vdupq_n_f32(INV_WAVE_EDGE);
    const float32x4_t v_iae  = vdupq_n_f32(INV_AURA_EDGE);
    const float32x4_t v_iaa  = vdupq_n_f32(INV_AA_EDGE);
    const float32x4_t v_ish  = vdupq_n_f32(INV_SHADOW_SP);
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
        /* Quick skip if all 4 pixels are outside the annulus */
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

        float32x4_t ar = vzero, ag = vzero, ab = vzero;
        float32x4_t w_cov = vzero;
        float32x4_t dark_aura = vzero;

        /* 1. Primary single sculpted Siri wave PEAK along pull vector (+dir)
         *    True concave-tapered bell peak: s = max(0, 1 - 1.45*(1 - cos_d)), env = s^3
         *    Symmetric across the crisp white ring baseline (av = |r - R|). */
        if (has_w1) {
            float32x4_t al = vmlaq_f32(vmulq_f32(c1, vdupq_n_f32(rp->dir_x)), s1, vdupq_n_f32(rp->dir_y));
            float32x4_t s_ang = vmaxq_f32(vzero, vsubq_f32(vone, vmulq_f32(vdupq_n_f32(1.45f), vsubq_f32(vone, al))));
            float32x4_t env = vmulq_f32(vmulq_f32(s_ang, s_ang), s_ang);
            float32x4_t h1 = vmulq_f32(vdupq_n_f32(rp->amp1), env);
            float32x4_t f1 = vbslq_f32(vcgtq_f32(h1, vdupq_n_f32(0.30f)),
                vsubq_f32(vone, neon_smoothstep_inv(vsubq_f32(h1, vdupq_n_f32(1.1f)), v_iwe, av, vzero, vone, vthree)),
                vzero);
            /* Subtle luminous white core glow right along the ring spine inside the peak */
            float32x4_t core1 = vmulq_f32(f1, vmulq_f32(env, vsubq_f32(vone,
                neon_smoothstep_inv(vzero, vdupq_n_f32(0.22f), av, vzero, vone, vthree))));
            float32x4_t glow1 = vmulq_f32(core1, vdupq_n_f32(0.38f));
            ar = vaddq_f32(vmlaq_f32(ar, f1, vdupq_n_f32(rp->col1_r)), glow1);
            ag = vaddq_f32(vmlaq_f32(ag, f1, vdupq_n_f32(rp->col1_g)), glow1);
            ab = vaddq_f32(vmlaq_f32(ab, f1, vdupq_n_f32(rp->col1_b)), glow1);
            w_cov = vmaxq_f32(w_cov, vmulq_f32(f1, vdupq_n_f32(0.88f * rp->bloom + 0.08f)));
            float32x4_t da1 = vmulq_f32(vdupq_n_f32(0.36f * rp->bloom),
                vsubq_f32(vone, neon_smoothstep_inv(h1, v_iae, av, vzero, vone, vthree)));
            dark_aura = vmaxq_f32(dark_aura, vbslq_f32(vcgtq_f32(h1, vdupq_n_f32(0.4f)), da1, vzero));
        }

        /* 2. Secondary fading peaked wave on vector turn (new Siri color -> additive white overlap!) */
        if (has_w2) {
            float32x4_t al2 = vmlaq_f32(vmulq_f32(c1, vdupq_n_f32(rp->dir2_x)), s1, vdupq_n_f32(rp->dir2_y));
            float32x4_t s_ang2 = vmaxq_f32(vzero, vsubq_f32(vone, vmulq_f32(vdupq_n_f32(1.45f), vsubq_f32(vone, al2))));
            float32x4_t env2 = vmulq_f32(vmulq_f32(s_ang2, s_ang2), s_ang2);
            float32x4_t h2 = vmulq_f32(vdupq_n_f32(rp->amp2), env2);
            float32x4_t f2 = vbslq_f32(vcgtq_f32(h2, vdupq_n_f32(0.30f)),
                vsubq_f32(vone, neon_smoothstep_inv(vsubq_f32(h2, vdupq_n_f32(1.1f)), v_iwe, av, vzero, vone, vthree)),
                vzero);
            ar = vmlaq_f32(ar, f2, vdupq_n_f32(rp->col2_r));
            ag = vmlaq_f32(ag, f2, vdupq_n_f32(rp->col2_g));
            ab = vmlaq_f32(ab, f2, vdupq_n_f32(rp->col2_b));
            w_cov = vmaxq_f32(w_cov, vmulq_f32(f2, vdupq_n_f32(0.86f * rp->turn_bloom)));
            float32x4_t da2 = vmulq_f32(vdupq_n_f32(0.34f * rp->turn_bloom),
                vsubq_f32(vone, neon_smoothstep_inv(h2, v_iae, av, vzero, vone, vthree)));
            dark_aura = vmaxq_f32(dark_aura, vbslq_f32(vcgtq_f32(h2, vdupq_n_f32(0.4f)), da2, vzero));
        }

        /* 3. Multi-wave circular Siri burst (ONLY on wake-up & physical knob press!) */
        if (has_burst) {
            float32x4_t c2 = vsubq_f32(vmulq_f32(vtwo, vmulq_f32(c1, c1)), vone);
            float32x4_t s2 = vmulq_f32(vtwo, vmulq_f32(s1, c1));
            float32x4_t c3 = vsubq_f32(vmulq_f32(c2, c1), vmulq_f32(s2, s1));
            float32x4_t s3 = vmlaq_f32(vmulq_f32(s2, c1), c2, s1);

            float32x4_t wb = vabsq_f32(vmlaq_f32(
                vmulq_f32(vmlaq_f32(vmulq_f32(c2, vdupq_n_f32(rp->cb2)), s2, vdupq_n_f32(rp->sb2)), vdupq_n_f32(0.72f)),
                vmlaq_f32(vmulq_f32(c3, vdupq_n_f32(rp->cb3)), s3, vdupq_n_f32(rp->sb3)), vdupq_n_f32(0.34f)));
            float32x4_t wp = vabsq_f32(vmlaq_f32(
                vmulq_f32(vmlaq_f32(vmulq_f32(c2, vdupq_n_f32(rp->cp2)), s2, vdupq_n_f32(rp->sp2)), vdupq_n_f32(0.72f)),
                vmlaq_f32(vmulq_f32(c3, vdupq_n_f32(rp->cp3)), s3, vdupq_n_f32(rp->sp3)), vdupq_n_f32(0.34f)));
            float32x4_t wg = vabsq_f32(vmlaq_f32(
                vmulq_f32(vmlaq_f32(vmulq_f32(c2, vdupq_n_f32(rp->cg2)), s2, vdupq_n_f32(rp->sg2)), vdupq_n_f32(0.72f)),
                vmlaq_f32(vmulq_f32(c3, vdupq_n_f32(rp->cg3)), s3, vdupq_n_f32(rp->sg3)), vdupq_n_f32(0.34f)));

            float32x4_t eb = vmlaq_f32(vdupq_n_f32(0.68f), vdupq_n_f32(0.32f),
                vmlaq_f32(vmulq_f32(c1, vdupq_n_f32(rp->cb1)), s1, vdupq_n_f32(rp->sb1)));
            float32x4_t ep = vmlaq_f32(vdupq_n_f32(0.68f), vdupq_n_f32(0.32f),
                vmlaq_f32(vmulq_f32(c1, vdupq_n_f32(rp->cp1)), s1, vdupq_n_f32(rp->sp1)));
            float32x4_t eg = vmlaq_f32(vdupq_n_f32(0.68f), vdupq_n_f32(0.32f),
                vmlaq_f32(vmulq_f32(c1, vdupq_n_f32(rp->cg1)), s1, vdupq_n_f32(rp->sg1)));

            /* Smooth concave pinch: x^1.5 = x * (x * rsqrt(x + eps)) */
            float32x4_t vba = vdupq_n_f32(rp->burst_amp);
            float32x4_t hb = vmulq_f32(vba, vmulq_f32(eb, vmulq_f32(wb, vmulq_f32(wb, neon_rsqrt(vaddq_f32(wb, v_eps))))));
            float32x4_t hp = vmulq_f32(vba, vmulq_f32(ep, vmulq_f32(wp, vmulq_f32(wp, neon_rsqrt(vaddq_f32(wp, v_eps))))));
            float32x4_t hg = vmulq_f32(vba, vmulq_f32(eg, vmulq_f32(wg, vmulq_f32(wg, neon_rsqrt(vaddq_f32(wg, v_eps))))));

            float32x4_t v_03 = vdupq_n_f32(0.30f);
            float32x4_t v_11 = vdupq_n_f32(1.1f);
            float32x4_t fb = vbslq_f32(vcgtq_f32(hb, v_03), vsubq_f32(vone, neon_smoothstep_inv(vsubq_f32(hb, v_11), v_iwe, av, vzero, vone, vthree)), vzero);
            float32x4_t fp = vbslq_f32(vcgtq_f32(hp, v_03), vsubq_f32(vone, neon_smoothstep_inv(vsubq_f32(hp, v_11), v_iwe, av, vzero, vone, vthree)), vzero);
            float32x4_t fg = vbslq_f32(vcgtq_f32(hg, v_03), vsubq_f32(vone, neon_smoothstep_inv(vsubq_f32(hg, v_11), v_iwe, av, vzero, vone, vthree)), vzero);

            ar = vmlaq_f32(ar, fb, vdupq_n_f32(0.16f)); ar = vmlaq_f32(ar, fp, vdupq_n_f32(0.96f)); ar = vmlaq_f32(ar, fg, vdupq_n_f32(0.20f));
            ag = vmlaq_f32(ag, fb, vdupq_n_f32(0.36f)); ag = vmlaq_f32(ag, fp, vdupq_n_f32(0.22f)); ag = vmlaq_f32(ag, fg, vdupq_n_f32(0.92f));
            ab = vmlaq_f32(ab, fb, vdupq_n_f32(0.96f)); ab = vmlaq_f32(ab, fp, vdupq_n_f32(0.50f)); ab = vmlaq_f32(ab, fg, vdupq_n_f32(0.62f));

            float32x4_t tri = vmulq_f32(vmulq_f32(fb, fp), fg);
            float32x4_t w3 = vmulq_f32(vminq_f32(vone, vmulq_f32(tri, vdupq_n_f32(1.4f))), vdupq_n_f32(0.45f));
            ar = vaddq_f32(ar, w3); ag = vaddq_f32(ag, w3); ab = vaddq_f32(ab, w3);

            float32x4_t fm = vmaxq_f32(fb, vmaxq_f32(fp, fg));
            float32x4_t hm = vmaxq_f32(hb, vmaxq_f32(hp, hg));
            w_cov = vmaxq_f32(w_cov, vmulq_f32(fm, vdupq_n_f32(0.88f * rp->burst + 0.08f)));
            float32x4_t dab = vmulq_f32(vdupq_n_f32(0.38f * rp->burst),
                vsubq_f32(vone, neon_smoothstep_inv(hm, v_iae, av, vzero, vone, vthree)));
            dark_aura = vmaxq_f32(dark_aura, vbslq_f32(vcgtq_f32(hm, vdupq_n_f32(0.4f)), dab, vzero));
        }

        /* 4. Crisp hollow white baseline ring (always stays crisp & pure white!) */
        float32x4_t ring_d = vsubq_f32(av, v_rhw);
        float32x4_t ring_a = vmulq_f32(vsubq_f32(vone, neon_smoothstep_inv(vdupq_n_f32(-0.75f), v_iaa, ring_d, vzero, vone, vthree)),
                                       vdupq_n_f32(0.96f));
        float32x4_t sh_s = vsubq_f32(vone, neon_smoothstep_inv(vzero, v_ish, ring_d, vzero, vone, vthree));
        float32x4_t ring_sh = vmulq_f32(vdupq_n_f32(0.46f), vmulq_f32(sh_s, sh_s));

        /* Composite: Shadow/Aura -> Additive Chromatic Siri Wave -> Crisp White Ring */
        float32x4_t wa = vminq_f32(vdupq_n_f32(0.95f), w_cov);
        float32x4_t sr = vmulq_f32(vminq_f32(vone, ar), wa);
        float32x4_t sg = vmulq_f32(vminq_f32(vone, ag), wa);
        float32x4_t sb = vmulq_f32(vminq_f32(vone, ab), wa);

        float32x4_t bg_a = vmaxq_f32(ring_sh, dark_aura);
        float32x4_t c1_a = vmlaq_f32(wa, bg_a, vsubq_f32(vone, wa));
        float32x4_t inv_ra = vsubq_f32(vone, ring_a);

        float32x4_t out_r = vmlaq_f32(ring_a, sr, inv_ra);
        float32x4_t out_g = vmlaq_f32(ring_a, sg, inv_ra);
        float32x4_t out_b = vmlaq_f32(ring_a, sb, inv_ra);
        float32x4_t out_a = vminq_f32(vone, vmlaq_f32(ring_a, c1_a, inv_ra));

        uint32x4_t vis = vandq_u32(in_ann, vcgtq_f32(out_a, v_002));
        out_r = vbslq_f32(vis, vminq_f32(out_r, out_a), vzero);
        out_g = vbslq_f32(vis, vminq_f32(out_g, out_a), vzero);
        out_b = vbslq_f32(vis, vminq_f32(out_b, out_a), vzero);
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

/* Portable scalar circular Siri ring pixel shader (exact match to ARMv7 NEON). */
static inline uint32_t render_ring_pixel_scalar(float dx, float dy, float dy2,
                                                const ring_params_t *rp,
                                                bool has_w1, bool has_w2, bool has_burst) {
    float r2 = dx * dx + dy2;
    if (r2 < rp->inner_r2 || r2 > rp->outer_r2) return 0u;
    float dist = sqrtf(r2);
    float inv_r = (dist > 1e-4f) ? (1.0f / dist) : 0.0f;
    float c1 = dx * inv_r;
    float s1 = dy * inv_r;
    float dv = dist - rp->R;
    float av = fabsf(dv);

    float ar = 0.0f, ag = 0.0f, ab = 0.0f;
    float w_cov = 0.0f, dark_aura = 0.0f;

    if (has_w1) {
        float al = c1 * rp->dir_x + s1 * rp->dir_y;
        float s_ang = 1.0f - 1.45f * (1.0f - al);
        if (s_ang > 0.0f) {
            float env = s_ang * s_ang * s_ang;
            float h1 = rp->amp1 * env;
            if (h1 > 0.30f) {
                float f1 = 1.0f - smoothstep_inv(h1 - 1.1f, INV_WAVE_EDGE, av);
                if (f1 > 0.002f) {
                    float glow1 = f1 * env * (1.0f - smoothstep_inv(0.0f, 0.22f, av)) * 0.38f;
                    ar += f1 * rp->col1_r + glow1;
                    ag += f1 * rp->col1_g + glow1;
                    ab += f1 * rp->col1_b + glow1;
                    float c = f1 * (0.88f * rp->bloom + 0.08f);
                    if (c > w_cov) w_cov = c;
                }
                if (h1 > 0.4f) {
                    float da1 = 0.36f * rp->bloom * (1.0f - smoothstep_inv(h1, INV_AURA_EDGE, av));
                    if (da1 > dark_aura) dark_aura = da1;
                }
            }
        }
    }

    if (has_w2) {
        float al2 = c1 * rp->dir2_x + s1 * rp->dir2_y;
        float s_ang2 = 1.0f - 1.45f * (1.0f - al2);
        if (s_ang2 > 0.0f) {
            float env2 = s_ang2 * s_ang2 * s_ang2;
            float h2 = rp->amp2 * env2;
            if (h2 > 0.30f) {
                float f2 = 1.0f - smoothstep_inv(h2 - 1.1f, INV_WAVE_EDGE, av);
                if (f2 > 0.002f) {
                    ar += f2 * rp->col2_r;
                    ag += f2 * rp->col2_g;
                    ab += f2 * rp->col2_b;
                    float c = f2 * (0.86f * rp->turn_bloom);
                    if (c > w_cov) w_cov = c;
                }
                if (h2 > 0.4f) {
                    float da2 = 0.34f * rp->turn_bloom * (1.0f - smoothstep_inv(h2, INV_AURA_EDGE, av));
                    if (da2 > dark_aura) dark_aura = da2;
                }
            }
        }
    }

    if (has_burst) {
        float c2 = 2.0f * c1 * c1 - 1.0f;
        float s2 = 2.0f * s1 * c1;
        float c3 = c2 * c1 - s2 * s1;
        float s3 = s2 * c1 + c2 * s1;

        float wb = fabsf((c2 * rp->cb2 + s2 * rp->sb2) * 0.72f + (c3 * rp->cb3 + s3 * rp->sb3) * 0.34f);
        float wp = fabsf((c2 * rp->cp2 + s2 * rp->sp2) * 0.72f + (c3 * rp->cp3 + s3 * rp->sp3) * 0.34f);
        float wg = fabsf((c2 * rp->cg2 + s2 * rp->sg2) * 0.72f + (c3 * rp->cg3 + s3 * rp->sg3) * 0.34f);

        float eb = 0.68f + 0.32f * (c1 * rp->cb1 + s1 * rp->sb1);
        float ep = 0.68f + 0.32f * (c1 * rp->cp1 + s1 * rp->sp1);
        float eg = 0.68f + 0.32f * (c1 * rp->cg1 + s1 * rp->sg1);

        float hb = rp->burst_amp * eb * wb * sqrtf(wb + 1e-5f);
        float hp = rp->burst_amp * ep * wp * sqrtf(wp + 1e-5f);
        float hg = rp->burst_amp * eg * wg * sqrtf(wg + 1e-5f);

        float fb = (hb > 0.30f) ? (1.0f - smoothstep_inv(hb - 1.1f, INV_WAVE_EDGE, av)) : 0.0f;
        float fp = (hp > 0.30f) ? (1.0f - smoothstep_inv(hp - 1.1f, INV_WAVE_EDGE, av)) : 0.0f;
        float fg = (hg > 0.30f) ? (1.0f - smoothstep_inv(hg - 1.1f, INV_WAVE_EDGE, av)) : 0.0f;

        float fm = fmaxf(fb, fmaxf(fp, fg));
        if (fm > 0.002f) {
            ar += fb * 0.16f + fp * 0.96f + fg * 0.20f;
            ag += fb * 0.36f + fp * 0.22f + fg * 0.92f;
            ab += fb * 0.96f + fp * 0.50f + fg * 0.62f;
            float tri = fb * fp * fg;
            if (tri > 0.01f) {
                float w3 = fminf(1.0f, tri * 1.4f) * 0.45f;
                ar += w3; ag += w3; ab += w3;
            }
            float cb = fm * (0.88f * rp->burst + 0.08f);
            if (cb > w_cov) w_cov = cb;
        }
        float hm = fmaxf(hb, fmaxf(hp, hg));
        if (hm > 0.4f) {
            float dab = 0.38f * rp->burst * (1.0f - smoothstep_inv(hm, INV_AURA_EDGE, av));
            if (dab > dark_aura) dark_aura = dab;
        }
    }

    /* Crisp hollow white baseline ring */
    float ring_d = av - rp->ring_half_w;
    float ring_a = (1.0f - smoothstep_inv(-0.75f, INV_AA_EDGE, ring_d)) * 0.96f;
    float ring_sh = 0.0f;
    if (ring_d > -1.0f && ring_d < 4.5f) {
        float s = 1.0f - smoothstep_inv(0.0f, INV_SHADOW_SP, ring_d);
        ring_sh = 0.46f * s * s;
    }

    float wa = fminf(0.95f, w_cov);
    float sr = fminf(1.0f, ar) * wa;
    float sg = fminf(1.0f, ag) * wa;
    float sb = fminf(1.0f, ab) * wa;

    float bg_a = fmaxf(ring_sh, dark_aura);
    float c1_a = wa + bg_a * (1.0f - wa);
    float inv_ra = 1.0f - ring_a;

    float out_r = ring_a + sr * inv_ra;
    float out_g = ring_a + sg * inv_ra;
    float out_b = ring_a + sb * inv_ra;
    float out_a = ring_a + c1_a * inv_ra;

    if (out_a <= 0.002f) return 0u;
    return pack_premul_rgba(out_r, out_g, out_b, out_a);
}

static void render_morphed_rgba(uint8_t *buf, int stride_bytes, int canvas_w, int canvas_h,
                                const cursor_state_t *st, float phase) {
    const bool pressed = (st->flags & CURSOR_FLAG_PRESSED) != 0;
    float w = (float)st->morph_w;
    float h = (float)st->morph_h;
    if (w > (float)(canvas_w - 16)) w = (float)(canvas_w - 16);
    if (h > (float)(canvas_h - 16)) h = (float)(canvas_h - 16);
    if (pressed) { w *= 0.94f; h *= 0.94f; }
    const float bx = w * 0.5f, by = h * 0.5f;
    const float cr = fminf(16.0f, fminf(bx, by) * 0.55f);
    const float cx = (float)canvas_w * 0.5f, cy = (float)canvas_h * 0.5f;
    const float fill_alpha = pressed ? 0.28f : 0.16f;
    const float rim_alpha  = pressed ? 0.96f : 0.92f;
    const float inv_max_b  = 1.0f / (fmaxf(bx, by) + 1.0f);
    const float cos_p = cosf(phase), sin_p = sinf(phase);

    int x0 = (int)floorf(cx - bx - 6.5f); if (x0 < 0) x0 = 0;
    int x1 = (int)ceilf(cx + bx + 6.5f);  if (x1 >= canvas_w) x1 = canvas_w - 1;
    int y0 = (int)floorf(cy - by - 6.5f); if (y0 < 0) y0 = 0;
    int y1 = (int)ceilf(cy + by + 6.5f);  if (y1 >= canvas_h) y1 = canvas_h - 1;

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
            float sh = 0.0f;
            if (d > -1.0f && d < 4.5f) {
                float s = 1.0f - smoothstep_inv(0.0f, INV_SHADOW_SP, d);
                sh = 0.42f * s * s;
            }
            float inside = 1.0f - smoothstep_inv(-0.75f, INV_AA_EDGE, d);
            float fa = inside * fill_alpha;
            float ra = inside * smoothstep_inv(-2.4f - 0.75f, INV_AA_EDGE, d) * rim_alpha;
            float head_a = fmaxf(fa, ra);
            float hr = head_a, hg = head_a, hb = head_a;
            if (ra > 0.05f) {
                float t_c = 0.5f + 0.5f * clampf((dx * cos_p + dy * sin_p) * inv_max_b, -1.0f, 1.0f);
                hr = head_a * (0.80f + 0.20f * (0.45f + 0.55f * (1.0f - t_c)));
                hg = head_a * (0.82f + 0.18f * (0.92f * t_c + 0.45f * (1.0f - t_c)));
            }
            float out_a = head_a + sh * (1.0f - head_a);
            row[px] = (out_a > 0.002f) ? pack_premul_rgba(hr, hg, hb, out_a) : 0u;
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
        render_morphed_rgba(buf, stride_bytes, canvas_w, canvas_h, st, phase);
        return;
    }

    const float bloom      = (anim && !pressed) ? clampf(anim->bloom, 0.0f, 1.0f) : 0.0f;
    const float turn_bloom = (anim && !pressed) ? clampf(anim->turn_bloom, 0.0f, 1.0f) : 0.0f;
    const float burst      = anim ? clampf(anim->burst, 0.0f, 1.0f) : 0.0f;
    const bool  has_w1     = (bloom > 0.015f);
    const bool  has_w2     = (turn_bloom > 0.015f);
    const bool  has_burst  = (burst > 0.015f);

    ring_params_t rp;
    memset(&rp, 0, sizeof(rp));
    float base_r = pressed ? 16.0f : (20.0f + 2.5f * bloom + 3.0f * burst);
    rp.R           = base_r;
    rp.ring_half_w = pressed ? 1.55f : 1.35f;
    rp.bloom       = bloom;
    rp.turn_bloom  = turn_bloom;
    rp.burst       = burst;

    rp.dir_x  = (anim && (anim->dir_x != 0.0f || anim->dir_y != 0.0f)) ? anim->dir_x : 1.0f;
    rp.dir_y  = (anim && (anim->dir_x != 0.0f || anim->dir_y != 0.0f)) ? anim->dir_y : 0.0f;
    rp.dir2_x = (anim && (anim->dir2_x != 0.0f || anim->dir2_y != 0.0f)) ? anim->dir2_x : -1.0f;
    rp.dir2_y = (anim && (anim->dir2_x != 0.0f || anim->dir2_y != 0.0f)) ? anim->dir2_y : 0.0f;

    uint8_t c1_i = anim ? (anim->color_idx & 3u) : 0u;
    uint8_t c2_i = anim ? (anim->color2_idx & 3u) : 1u;
    rp.col1_r = k_siri_palette[c1_i][0]; rp.col1_g = k_siri_palette[c1_i][1]; rp.col1_b = k_siri_palette[c1_i][2];
    rp.col2_r = k_siri_palette[c2_i][0]; rp.col2_g = k_siri_palette[c2_i][1]; rp.col2_b = k_siri_palette[c2_i][2];

    rp.amp1      = (14.5f + 2.0f * sinf(phase * 1.4f)) * bloom;
    rp.amp2      = (14.0f + 1.8f * cosf(phase * 1.3f)) * turn_bloom;
    rp.burst_amp = 13.5f * burst;

    if (has_burst) {
        rp.cb2 = cosf(phase * 1.15f + 0.4f);  rp.sb2 = sinf(phase * 1.15f + 0.4f);
        rp.cb1 = cosf(phase * 0.55f + 0.9f);  rp.sb1 = sinf(phase * 0.55f + 0.9f);
        rp.cp2 = cosf(phase * 1.15f + 2.45f); rp.sp2 = sinf(phase * 1.15f + 2.45f);
        rp.cp1 = cosf(-phase * 0.65f + 2.1f); rp.sp1 = sinf(-phase * 0.65f + 2.1f);
        rp.cg2 = cosf(phase * 1.15f + 4.40f); rp.sg2 = sinf(phase * 1.15f + 4.40f);
        rp.cg1 = cosf(phase * 0.70f + 3.9f);  rp.sg1 = sinf(phase * 0.70f + 3.9f);
        rp.cb3 = cosf(-phase * 1.6f + 1.1f);  rp.sb3 = sinf(-phase * 1.6f + 1.1f);
        rp.cp3 = cosf(-phase * 1.4f + 3.1f);  rp.sp3 = sinf(-phase * 1.4f + 3.1f);
        rp.cg3 = cosf(-phase * 1.5f + 5.1f);  rp.sg3 = sinf(-phase * 1.5f + 5.1f);
    }

    float max_bulge = fmaxf(fmaxf(rp.amp1, rp.amp2), rp.burst_amp);
    float outer_r = rp.R + max_bulge + 7.5f;
    float inner_r = fmaxf(0.0f, rp.R - max_bulge - 7.5f);
    rp.outer_r2 = outer_r * outer_r;
    rp.inner_r2 = inner_r * inner_r;

    const float cx = (float)canvas_w * 0.5f;
    const float cy = (float)canvas_h * 0.5f;
    int y0 = (int)floorf(cy - outer_r); if (y0 < 0) y0 = 0;
    int y1 = (int)ceilf(cy + outer_r);  if (y1 >= canvas_h) y1 = canvas_h - 1;

    /* Zero rows above and below the active ring bbox (zero double-writes inside active rows). */
    if (y0 > 0) memset(buf, 0, (size_t)stride_bytes * (size_t)y0);
    if (y1 + 1 < canvas_h) {
        memset(buf + (size_t)(y1 + 1) * (size_t)stride_bytes, 0,
               (size_t)stride_bytes * (size_t)(canvas_h - 1 - y1));
    }

    for (int py = y0; py <= y1; py++) {
        uint32_t *row = (uint32_t *)(buf + (size_t)py * (size_t)stride_bytes);
        float dy = ((float)py + 0.5f) - cy;
        float dy2 = dy * dy;
        float span = sqrtf(fmaxf(0.0f, rp.outer_r2 - dy2));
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
            render_ring_span_neon(row, px, neon_end, dy, cx, &rp, has_w1, has_w2, has_burst);
            px = neon_end + 1;
        }
#endif
        for (; px <= rx1; px++) {
            float dx = ((float)px + 0.5f) - cx;
            row[px] = render_ring_pixel_scalar(dx, dy, dy2, &rp, has_w1, has_w2, has_burst);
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
                        float *burst_t, bool *was_pressed,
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
        anim->turn_bloom = 0.0f;
        anim->burst = 0.0f;
        *burst_t = 0.0f;
        *was_pressed = false;
        return false;
    }

    float dt = (*last_anim_ms == 0u || now <= *last_anim_ms)
        ? 0.016f
        : clampf((float)(now - *last_anim_ms) * 0.001f, 0.004f, 0.080f);
    *last_anim_ms = now;

    bool pressed = (st->flags & CURSOR_FLAG_PRESSED) != 0;
    float prev_bloom = anim->bloom;
    float prev_turn  = anim->turn_bloom;
    float prev_burst = anim->burst;

    if (!*last_visible) {
        *prev_x = (int)st->x;
        *prev_y = (int)st->y;
        *vel_x = 0.0f; *vel_y = 0.0f;
        anim->bloom = 0.0f;
        anim->turn_bloom = 0.0f;
        /* Wake-up triggers the full 3-lobe circular Siri wave (~380 ms)! */
        *burst_t = 0.01f;
        *was_pressed = pressed;
    } else {
        /* Physical knob click also triggers a crisp circular Siri burst! */
        if (pressed && !*was_pressed) {
            *burst_t = 0.12f;
        }
        *was_pressed = pressed;

        if (new_cmd && ((int)st->x != *prev_x || (int)st->y != *prev_y)) {
            float dx = (float)((int)st->x - *prev_x);
            float dy = (float)((int)st->y - *prev_y);
            *prev_x = (int)st->x;
            *prev_y = (int)st->y;
            float ivx = dx / dt;
            float ivy = dy / dt;
            *vel_x = 0.55f * ivx + 0.45f * (*vel_x);
            *vel_y = 0.55f * ivy + 0.45f * (*vel_y);
        } else {
            float decay = 1.0f - clampf(dt * 9.5f, 0.0f, 0.85f);
            *vel_x *= decay;
            *vel_y *= decay;
        }
    }

    /* Advance wake/press multi-wave burst envelope (rises quickly, fades smoothly over ~380 ms). */
    if (*burst_t > 0.0f) {
        *burst_t += dt * 2.65f;
        if (*burst_t >= 1.0f) {
            *burst_t = 0.0f;
            anim->burst = 0.0f;
        } else {
            float rise = smoothstepf(0.0f, 0.20f, *burst_t);
            float fall = 1.0f - smoothstepf(0.32f, 1.0f, *burst_t);
            anim->burst = rise * fall;
        }
    } else {
        anim->burst = 0.0f;
    }

    float speed = sqrtf((*vel_x) * (*vel_x) + (*vel_y) * (*vel_y));
    float target_bloom = ((st->flags & (CURSOR_FLAG_PRESSED | CURSOR_FLAG_MORPHED)) != 0)
        ? 0.0f
        : smoothstepf(45.0f, 820.0f, speed);

    /* Detect meaningful direction change -> spawn 2nd wave handoff & advance Siri color! */
    if (speed > 85.0f) {
        float nx = (*vel_x) / speed;
        float ny = (*vel_y) / speed;
        float dot = nx * anim->dir_x + ny * anim->dir_y;
        if (anim->bloom > 0.25f && dot < 0.82f) {
            /* Hand old vector & color off to fading Wave 2; start fresh Siri color on new vector! */
            anim->dir2_x     = anim->dir_x;
            anim->dir2_y     = anim->dir_y;
            anim->color2_idx = anim->color_idx;
            anim->turn_bloom = fmaxf(anim->turn_bloom, anim->bloom * 0.92f);
            anim->color_idx  = (uint8_t)((anim->color_idx + 1u) & 3u);
            anim->dir_x      = nx;
            anim->dir_y      = ny;
        } else {
            float sl = clampf(dt * 18.0f, 0.0f, 1.0f);
            float rx = anim->dir_x + (nx - anim->dir_x) * sl;
            float ry = anim->dir_y + (ny - anim->dir_y) * sl;
            float rlen = sqrtf(rx * rx + ry * ry);
            if (rlen > 0.001f) { anim->dir_x = rx / rlen; anim->dir_y = ry / rlen; }
        }
    }

    /* Smooth spring for primary wave + silky fade-out for turn handoff wave. */
    float rate = (target_bloom > anim->bloom) ? 20.0f : 10.5f;
    anim->bloom += (target_bloom - anim->bloom) * clampf(dt * rate, 0.0f, 1.0f);
    if (anim->bloom < 0.012f && target_bloom < 0.012f) anim->bloom = 0.0f;

    if (anim->turn_bloom > 0.0f) {
        anim->turn_bloom *= (1.0f - clampf(dt * 6.5f, 0.0f, 0.85f));
        if (anim->turn_bloom < 0.015f) anim->turn_bloom = 0.0f;
    }

    if (anim->bloom > 0.012f || anim->turn_bloom > 0.012f || anim->burst > 0.012f) {
        anim->phase += dt * (4.2f + 5.5f * fmaxf(anim->bloom, anim->burst));
        if (anim->phase > 628.3185f) anim->phase -= 628.3185f;
    }

    bool animating = (anim->bloom > 0.012f) || (prev_bloom > 0.012f)
                  || (anim->turn_bloom > 0.012f) || (prev_turn > 0.012f)
                  || (anim->burst > 0.012f) || (prev_burst > 0.012f);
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
    return (anim->bloom > 0.012f) || (anim->turn_bloom > 0.012f) || (*burst_t > 0.0f);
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
    float burst_t = 0.0f;
    bool was_pressed = false;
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
                                     &anim, &vel_x, &vel_y, &burst_t, &was_pressed,
                                     &last_anim_ms, &prev_x, &prev_y);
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
            LOG_INFO(LOG_MODULE, "native QNX Screen Siri-ring cursor overlay ready (%dx%d display=%d z=%d)",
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
