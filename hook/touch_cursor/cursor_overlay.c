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
#define CURSOR_ANIM_DT_MS     16u    /* ~60 Hz bloom spring settle */

/* ============================================================
 * Ultra-fast math helpers (zero expf/sinf/division in pixel loop!)
 * ============================================================ */
#define INV_WAVE_EDGE 0.35714287f  /* 1.0f / 2.8f */
#define INV_AURA_EDGE 0.18181819f  /* 1.0f / 5.5f */
#define INV_AA_EDGE   0.66666669f  /* 1.0f / 1.5f */
#define INV_SHADOW_SP 0.22222222f  /* 1.0f / 4.5f */
#define INV_DOT_AA    0.71428573f  /* 1.0f / 1.4f */

static inline float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float smoothstepf(float edge0, float edge1, float x) {
    float t = clampf((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

/* Division-free smoothstep when 1/(edge1 - edge0) is precomputed. */
static inline float smoothstep_inv(float edge0, float inv_span, float x) {
    float t = clampf((x - edge0) * inv_span, 0.0f, 1.0f);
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
    float outside = (ox > 0.0f && oy > 0.0f) ? sqrtf(ox * ox + oy * oy) : (ox + oy);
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

/* Clip [xmin, xmax] against linear inequality: lo <= a*x + b <= hi. */
static inline void clip_scanline_interval(float a, float b, float lo, float hi,
                                          float *xmin, float *xmax) {
    if (*xmin > *xmax) return;
    if (fabsf(a) < 1e-6f) {
        if (b < lo || b > hi) { *xmin = 1.0f; *xmax = -1.0f; }
        return;
    }
    float inv_a = 1.0f / a;
    float t1 = (lo - b) * inv_a;
    float t2 = (hi - b) * inv_a;
    if (t1 > t2) { float tmp = t1; t1 = t2; t2 = tmp; }
    if (t1 > *xmin) *xmin = t1;
    if (t2 < *xmax) *xmax = t2;
}

typedef struct {
    float bloom;
    float wake;
    float dir_x, dir_y;
    float u0, u1, u2, u_spine;
    float inv_l0, inv_l1, inv_l2, inv_spine;
    float amp0, amp1, amp2;
    float siri_v_limit;
    float cov_scale;
    float aura_gain;
    /* Concentric wake-up ripple rings (expanding outward from white orb on wake) */
    float r_w0, r_w1, r_w2;
    float a_w0, a_w1, a_w2;
    float wake_max_r;
} siri_params_t;

#if CURSOR_HAVE_NEON
static inline float32x4_t neon_bell(float32x4_t t, float32x4_t vzero, float32x4_t vone) {
    float32x4_t s = vmaxq_f32(vzero, vsubq_f32(vone, vmulq_f32(t, t)));
    return vmulq_f32(vmulq_f32(s, s), s);
}

static inline float32x4_t neon_smoothstep_inv(float32x4_t edge0, float32x4_t inv_span,
                                              float32x4_t x, float32x4_t vzero,
                                              float32x4_t vone, float32x4_t vthree) {
    float32x4_t t = vminq_f32(vone, vmaxq_f32(vzero, vmulq_f32(vsubq_f32(x, edge0), inv_span)));
    return vmulq_f32(vmulq_f32(t, t), vsubq_f32(vthree, vaddq_f32(t, t)));
}

/* Fast ARMv7 NEON 23-bit reciprocal (1 Newton-Raphson step, 3 cycles for 4 lanes). */
static inline float32x4_t neon_rcp(float32x4_t x) {
    float32x4_t r = vrecpeq_f32(x);
    return vmulq_f32(r, vrecpsq_f32(x, r));
}

/* 4-pixel-wide ARMv7 NEON Siri chromatic liquid wave shader (branchless, zero division). */
static inline void render_siri_span_neon(uint32_t *row, int x_start, int x_end,
                                         float dy, float cx, const siri_params_t *sp) {
    const float32x4_t vzero  = vdupq_n_f32(0.0f);
    const float32x4_t vone   = vdupq_n_f32(1.0f);
    const float32x4_t vthree = vdupq_n_f32(3.0f);
    const float32x4_t v_035  = vdupq_n_f32(0.35f);
    const float32x4_t v_05   = vdupq_n_f32(0.5f);
    const float32x4_t v_14   = vdupq_n_f32(1.4f);
    const float32x4_t v_255  = vdupq_n_f32(255.0f);
    const float32x4_t v_002  = vdupq_n_f32(0.002f);

    const float32x4_t v_u0   = vdupq_n_f32(sp->u0);
    const float32x4_t v_u1   = vdupq_n_f32(sp->u1);
    const float32x4_t v_u2   = vdupq_n_f32(sp->u2);
    const float32x4_t v_usp  = vdupq_n_f32(sp->u_spine);
    const float32x4_t v_il0  = vdupq_n_f32(sp->inv_l0);
    const float32x4_t v_il1  = vdupq_n_f32(sp->inv_l1);
    const float32x4_t v_il2  = vdupq_n_f32(sp->inv_l2);
    const float32x4_t v_isp  = vdupq_n_f32(sp->inv_spine);
    const float32x4_t v_a0   = vdupq_n_f32(sp->amp0);
    const float32x4_t v_a1   = vdupq_n_f32(sp->amp1);
    const float32x4_t v_a2   = vdupq_n_f32(sp->amp2);
    const float32x4_t v_iwe  = vdupq_n_f32(INV_WAVE_EDGE);
    const float32x4_t v_iae  = vdupq_n_f32(INV_AURA_EDGE);
    const float32x4_t v_blm  = vdupq_n_f32(sp->bloom);
    const float32x4_t v_cov  = vdupq_n_f32(sp->cov_scale);
    const float32x4_t v_ag   = vdupq_n_f32(sp->aura_gain);

    const float dx0 = ((float)x_start + 0.5f) - cx;
    const float du_step = 4.0f * sp->dir_x;
    const float dv_step = -4.0f * sp->dir_y;
    const float u_base = dx0 * sp->dir_x + dy * sp->dir_y;
    const float v_base = -dx0 * sp->dir_y + dy * sp->dir_x;
    const float u_init[4] = { u_base, u_base + sp->dir_x, u_base + 2.0f * sp->dir_x, u_base + 3.0f * sp->dir_x };
    const float v_init[4] = { v_base, v_base - sp->dir_y, v_base - 2.0f * sp->dir_y, v_base - 3.0f * sp->dir_y };
    float32x4_t vu = vld1q_f32(u_init);
    float32x4_t vv = vld1q_f32(v_init);
    const float32x4_t v_du = vdupq_n_f32(du_step);
    const float32x4_t v_dv = vdupq_n_f32(dv_step);

    for (int px = x_start; px <= x_end; px += 4, vu = vaddq_f32(vu, v_du), vv = vaddq_f32(vv, v_dv)) {
        float32x4_t av = vabsq_f32(vv);

        float32x4_t e0 = neon_bell(vmulq_f32(vsubq_f32(vu, v_u0), v_il0), vzero, vone);
        float32x4_t e1 = neon_bell(vmulq_f32(vsubq_f32(vu, v_u1), v_il1), vzero, vone);
        float32x4_t e2 = neon_bell(vmulq_f32(vsubq_f32(vu, v_u2), v_il2), vzero, vone);

        float32x4_t h0 = vmulq_f32(v_a0, e0);
        float32x4_t h1 = vmulq_f32(v_a1, e1);
        float32x4_t h2 = vmulq_f32(v_a2, e2);

        float32x4_t w0 = vbslq_f32(vcgtq_f32(h0, v_035),
            vsubq_f32(vone, neon_smoothstep_inv(vsubq_f32(h0, v_14), v_iwe, av, vzero, vone, vthree)), vzero);
        float32x4_t w1 = vbslq_f32(vcgtq_f32(h1, v_035),
            vsubq_f32(vone, neon_smoothstep_inv(vsubq_f32(h1, v_14), v_iwe, av, vzero, vone, vthree)), vzero);
        float32x4_t w2 = vbslq_f32(vcgtq_f32(h2, v_035),
            vsubq_f32(vone, neon_smoothstep_inv(vsubq_f32(h2, v_14), v_iwe, av, vzero, vone, vthree)), vzero);

        /* Razor-thin glowing Siri central filament */
        float32x4_t sp_env = neon_bell(vmulq_f32(vsubq_f32(vu, v_usp), v_isp), vzero, vone);
        float32x4_t f_inv = neon_rcp(vmlaq_f32(vdupq_n_f32(0.80f), vdupq_n_f32(1.45f), sp_env));
        float32x4_t f_raw = vmulq_f32(
            vsubq_f32(vone, neon_smoothstep_inv(v_035, f_inv, av, vzero, vone, vthree)),
            vmulq_f32(vmlaq_f32(vdupq_n_f32(0.45f), vdupq_n_f32(0.55f), sp_env), v_blm));
        uint32x4_t m_fil = vandq_u32(vcgtq_f32(sp_env, vdupq_n_f32(0.01f)), vcltq_f32(av, vdupq_n_f32(3.6f)));
        float32x4_t filament = vbslq_f32(m_fil, f_raw, vzero);

        float32x4_t w_max = vmaxq_f32(w0, vmaxq_f32(w1, w2));
        float32x4_t hmax  = vmaxq_f32(h0, vmaxq_f32(h1, h2));

        float32x4_t dark_aura = vbslq_f32(vcgtq_f32(hmax, v_05),
            vmulq_f32(v_ag, vsubq_f32(vone, neon_smoothstep_inv(hmax, v_iae, av, vzero, vone, vthree))), vzero);

        float32x4_t ov01 = vmulq_f32(w0, w1);
        float32x4_t ov12 = vmulq_f32(w1, w2);
        float32x4_t ov02 = vmulq_f32(w0, w2);

        float32x4_t cr_w = vmlaq_f32(vmlaq_f32(vmulq_f32(w0, vdupq_n_f32(0.14f)), w1, vdupq_n_f32(0.84f)), w2, vdupq_n_f32(0.14f));
        float32x4_t cg_w = vmlaq_f32(vmlaq_f32(vmulq_f32(w0, vdupq_n_f32(0.88f)), w1, vdupq_n_f32(0.15f)), w2, vdupq_n_f32(0.38f));
        float32x4_t cb_w = vmlaq_f32(vmlaq_f32(vmulq_f32(w0, vdupq_n_f32(0.56f)), w1, vdupq_n_f32(0.34f)), w2, vdupq_n_f32(0.95f));

        /* Electric lilac-violet where crimson + cobalt overlap */
        float32x4_t t12 = vminq_f32(vone, vmaxq_f32(vzero, vmulq_f32(ov12, vsubq_f32(vone, vmulq_f32(vdupq_n_f32(0.85f), w0)))));
        cr_w = vmlaq_f32(cr_w, vsubq_f32(vdupq_n_f32(0.72f), cr_w), t12);
        cg_w = vmlaq_f32(cg_w, vsubq_f32(vdupq_n_f32(0.44f), cg_w), t12);
        cb_w = vmlaq_f32(cb_w, vsubq_f32(vone,               cb_w), t12);

        /* Cyan glint where emerald meets cobalt */
        float32x4_t t02 = vminq_f32(vone, vmulq_f32(ov02, vdupq_n_f32(0.65f)));
        cg_w = vminq_f32(vone, vmlaq_f32(cg_w, vdupq_n_f32(0.25f), t02));
        cb_w = vminq_f32(vone, vmlaq_f32(cb_w, vdupq_n_f32(0.35f), t02));

        /* Sculpted pure-white Siri diamond core */
        float32x4_t frac = vsubq_f32(vone, vmulq_f32(av, neon_rcp(vaddq_f32(h0, vone))));
        float32x4_t diamond = vminq_f32(vone, vmaxq_f32(vzero,
            vmulq_f32(ov01, vmlaq_f32(vdupq_n_f32(0.65f), vdupq_n_f32(0.35f), frac))));
        float32x4_t wh = vminq_f32(vone, vmlaq_f32(vmulq_f32(diamond, vdupq_n_f32(0.96f)), filament, vdupq_n_f32(0.98f)));
        float32x4_t inv_wh = vsubq_f32(vone, wh);

        float32x4_t ar = vminq_f32(vone, vmlaq_f32(vmulq_f32(cr_w, inv_wh), vdupq_n_f32(0.98f), wh));
        float32x4_t ag = vminq_f32(vone, vmlaq_f32(vmulq_f32(cg_w, inv_wh), vone,               wh));
        float32x4_t ab = vminq_f32(vone, vmlaq_f32(vmulq_f32(cb_w, inv_wh), vone,               wh));

        float32x4_t sa = vminq_f32(vdupq_n_f32(0.96f), vmaxq_f32(vmulq_f32(w_max, v_cov), filament));
        uint32x4_t has_w = vorrq_u32(vcgtq_f32(w_max, v_002), vcgtq_f32(filament, v_002));
        sa = vbslq_f32(has_w, sa, vzero);
        dark_aura = vbslq_f32(has_w, dark_aura, vzero);

        float32x4_t sr = vmulq_f32(ar, sa);
        float32x4_t sg = vmulq_f32(ag, sa);
        float32x4_t sb = vmulq_f32(ab, sa);
        float32x4_t out_a = vminq_f32(vone, vmlaq_f32(sa, dark_aura, vsubq_f32(vone, sa)));

        uint32x4_t vis = vcgtq_f32(out_a, v_002);
        sr    = vbslq_f32(vis, vminq_f32(sr, out_a), vzero);
        sg    = vbslq_f32(vis, vminq_f32(sg, out_a), vzero);
        sb    = vbslq_f32(vis, vminq_f32(sb, out_a), vzero);
        out_a = vbslq_f32(vis, out_a, vzero);

        uint32x4_t r8 = vcvtq_u32_f32(vmlaq_f32(v_05, sr,    v_255));
        uint32x4_t g8 = vcvtq_u32_f32(vmlaq_f32(v_05, sg,    v_255));
        uint32x4_t b8 = vcvtq_u32_f32(vmlaq_f32(v_05, sb,    v_255));
        uint32x4_t a8 = vcvtq_u32_f32(vmlaq_f32(v_05, out_a, v_255));

        uint32x4_t px32 = vorrq_u32(
            vorrq_u32(r8, vshlq_n_u32(g8, 8)),
            vorrq_u32(vshlq_n_u32(b8, 16), vshlq_n_u32(a8, 24)));
        vst1q_u32(row + px, px32);
    }
}
#endif /* CURSOR_HAVE_NEON */

/* Fast scalar pixel shader (division-free wave + wake ripples + crisp white orb). */
static inline uint32_t render_pixel_scalar(float dx, float dy, float adx, float ady,
                                           bool has_siri, bool has_wake, bool in_head,
                                           const siri_params_t *sp,
                                           bool morphed, bool pressed,
                                           float bx, float by, float cr,
                                           float fill_alpha, float rim_width, float rim_alpha,
                                           float shadow_alpha, float shadow_spread,
                                           float cos_p, float sin_p, float inv_max_b) {
    float sr = 0.0f, sg = 0.0f, sb = 0.0f, sa_wave = 0.0f, dark_aura = 0.0f;

    /* ---- Layer 1A: Expanding Siri Chromatic Wake Ripples (on pad touch wake) ---- */
    if (has_wake) {
        float r2 = dx * dx + dy * dy;
        float maxr = sp->wake_max_r;
        if (r2 <= maxr * maxr) {
            float dist = sqrtf(r2);
            /* 3 staggered chromatic rings: Emerald (outer), Rose Crimson (mid), Cobalt (inner) */
            float k0 = sp->a_w0 * bellf((dist - sp->r_w0) * 0.105f);
            float k1 = sp->a_w1 * bellf((dist - sp->r_w1) * 0.115f);
            float k2 = sp->a_w2 * bellf((dist - sp->r_w2) * 0.125f);
            float kmax = fmaxf(k0, fmaxf(k1, k2));
            if (kmax > 0.004f) {
                float ov01 = k0 * k1;
                float ov12 = k1 * k2;
                float wr = k0 * 0.14f + k1 * 0.88f + k2 * 0.18f;
                float wg = k0 * 0.90f + k1 * 0.18f + k2 * 0.42f;
                float wb = k0 * 0.62f + k1 * 0.42f + k2 * 0.98f;
                if (ov12 > 0.005f) {
                    float t = fminf(1.0f, ov12 * 1.4f);
                    wr += (0.72f - wr) * t;
                    wg += (0.44f - wg) * t;
                    wb += (1.00f - wb) * t;
                }
                float wh = fminf(1.0f, ov01 * 1.6f);
                float inv_wh = 1.0f - wh;
                float ar = fminf(1.0f, wr * inv_wh + 0.98f * wh);
                float ag = fminf(1.0f, wg * inv_wh + 1.00f * wh);
                float ab = fminf(1.0f, wb * inv_wh + 1.00f * wh);
                float wa = fminf(0.92f, kmax * 1.15f);
                sa_wave = wa;
                sr = ar * wa;
                sg = ag * wa;
                sb = ab * wa;
                dark_aura = 0.28f * wa;
            }
        }
    }

    /* ---- Layer 1B: Siri Chromatic Wave Stretching Out in Pull Direction (+dir) ---- */
    if (has_siri) {
        float v = -dx * sp->dir_y + dy * sp->dir_x;
        float av = fabsf(v);
        if (av <= sp->siri_v_limit) {
            float u = dx * sp->dir_x + dy * sp->dir_y;

            float e0 = bellf((u - sp->u0) * sp->inv_l0);
            float e1 = bellf((u - sp->u1) * sp->inv_l1);
            float e2 = bellf((u - sp->u2) * sp->inv_l2);

            float h0 = sp->amp0 * e0;
            float h1 = sp->amp1 * e1;
            float h2 = sp->amp2 * e2;

            float w0 = (h0 > 0.35f) ? (1.0f - smoothstep_inv(h0 - 1.4f, INV_WAVE_EDGE, av)) : 0.0f;
            float w1 = (h1 > 0.35f) ? (1.0f - smoothstep_inv(h1 - 1.4f, INV_WAVE_EDGE, av)) : 0.0f;
            float w2 = (h2 > 0.35f) ? (1.0f - smoothstep_inv(h2 - 1.4f, INV_WAVE_EDGE, av)) : 0.0f;

            float spine_env = bellf((u - sp->u_spine) * sp->inv_spine);
            float filament = (spine_env > 0.01f && av < 3.6f)
                ? (1.0f - smoothstep_inv(0.35f, 1.0f / (0.80f + 1.45f * spine_env), av))
                  * (0.45f + 0.55f * spine_env) * sp->bloom
                : 0.0f;

            float w_max = fmaxf(w0, fmaxf(w1, w2));
            if (w_max > 0.002f || filament > 0.002f) {
                float hmax = fmaxf(h0, fmaxf(h1, h2));
                if (hmax > 0.5f) {
                    float da_siri = sp->aura_gain * (1.0f - smoothstep_inv(hmax, INV_AURA_EDGE, av));
                    if (da_siri > dark_aura) dark_aura = da_siri;
                }

                float ov01 = w0 * w1;
                float ov12 = w1 * w2;
                float ov02 = w0 * w2;

                float cr_w = w0 * 0.14f + w1 * 0.84f + w2 * 0.14f;
                float cg_w = w0 * 0.88f + w1 * 0.15f + w2 * 0.38f;
                float cb_w = w0 * 0.56f + w1 * 0.34f + w2 * 0.95f;

                if (ov12 > 0.01f) {
                    float t12 = clampf(ov12 * (1.0f - 0.85f * w0), 0.0f, 1.0f);
                    cr_w += (0.72f - cr_w) * t12;
                    cg_w += (0.44f - cg_w) * t12;
                    cb_w += (1.00f - cb_w) * t12;
                }
                if (ov02 > 0.01f) {
                    float t02 = clampf(ov02 * 0.65f, 0.0f, 1.0f);
                    cg_w = fminf(1.0f, cg_w + 0.25f * t02);
                    cb_w = fminf(1.0f, cb_w + 0.35f * t02);
                }
                float diamond = (ov01 > 0.002f)
                    ? clampf(ov01 * (0.65f + 0.35f * (1.0f - av / (h0 + 1.0f))), 0.0f, 1.0f)
                    : 0.0f;
                float wh = clampf(diamond * 0.96f + filament * 0.98f, 0.0f, 1.0f);
                float inv_wh = 1.0f - wh;

                float ar = fminf(1.0f, cr_w * inv_wh + 0.98f * wh);
                float ag = fminf(1.0f, cg_w * inv_wh + 1.00f * wh);
                float ab = fminf(1.0f, cb_w * inv_wh + 1.00f * wh);

                float sa_siri = fminf(0.96f, fmaxf(w_max * sp->cov_scale, filament));
                /* Composite Siri pull wave over any active wake ripple */
                float inv_ss = 1.0f - sa_siri;
                sr = ar * sa_siri + sr * inv_ss;
                sg = ag * sa_siri + sg * inv_ss;
                sb = ab * sa_siri + sb * inv_ss;
                sa_wave = sa_siri + sa_wave * inv_ss;
            }
        }
    }

    if (!in_head && sa_wave <= 0.002f && dark_aura <= 0.002f) return 0u;

    /* ---- Layer 2: Crisp White Cursor Circle (always stays bright & white!) ---- */
    float sh = 0.0f, head_a = 0.0f, hr = 0.0f, hg = 0.0f, hb = 0.0f;
    if (in_head) {
        float d = sd_round_box(dx, dy, bx, by, cr);

        if (d > -1.0f && d < shadow_spread) {
            float s = 1.0f - smoothstep_inv(0.0f, INV_SHADOW_SP, d);
            sh = shadow_alpha * s * s;
        }
        float inside = 1.0f - smoothstep_inv(-0.75f, INV_AA_EDGE, d);
        float fa = inside * fill_alpha;

        float rim_inner = smoothstep_inv(-rim_width - 0.75f, INV_AA_EDGE, d);
        float ra = inside * rim_inner * rim_alpha;

        head_a = fmaxf(fa, ra);
        hr = head_a; hg = head_a; hb = head_a;
        /* Subtle iridescent shimmer only on morphed button highlight rim */
        if (morphed && ra > 0.05f) {
            float ang_w = (dx * cos_p + dy * sin_p) * inv_max_b;
            float t_c = 0.5f + 0.5f * clampf(ang_w, -1.0f, 1.0f);
            float tr = 0.80f + 0.20f * (0.45f + 0.55f * (1.0f - t_c));
            float tg = 0.82f + 0.18f * (0.92f * t_c + 0.45f * (1.0f - t_c));
            hr = head_a * tr;
            hg = head_a * tg;
        }
    }
    (void)adx; (void)ady; (void)pressed;

    float bg_a = fmaxf(sh, dark_aura);
    float c1_a = sa_wave + bg_a * (1.0f - sa_wave);
    float inv_ha = 1.0f - head_a;
    float out_r = hr + sr * inv_ha;
    float out_g = hg + sg * inv_ha;
    float out_b = hb + sb * inv_ha;
    float out_a = head_a + c1_a * inv_ha;

    if (out_a <= 0.002f) return 0u;
    return pack_premul_rgba(out_r, out_g, out_b, out_a);
}

static void render_rgba_internal(uint8_t *buf, int stride_bytes,
                                 int canvas_w, int canvas_h,
                                 const cursor_state_t *st,
                                 const cursor_anim_t *anim,
                                 int *out_dirty_rect) {
    if (!buf || stride_bytes < canvas_w * 4 || canvas_w <= 0 || canvas_h <= 0 || !st) return;

    const bool pressed = (st->flags & CURSOR_FLAG_PRESSED) != 0;
    const bool morphed = (st->flags & CURSOR_FLAG_MORPHED) != 0
                         && st->morph_w >= 32 && st->morph_h >= 32;

    const float bloom = (anim && !pressed && !morphed) ? clampf(anim->bloom, 0.0f, 1.0f) : 0.0f;
    const float wake  = (anim && !morphed) ? clampf(anim->wake, 0.0f, 1.0f) : 0.0f;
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
        /* Crisp pure-white cursor orb (gentle pop on wake, shrinks cleanly on press). */
        float wake_pop = (wake > 0.001f && wake < 0.35f)
            ? (0.72f + 0.28f * smoothstepf(0.0f, 0.35f, wake))
            : 1.0f;
        float r = 15.0f * wake_pop;
        if (pressed) r *= 0.80f;
        bx = r;
        by = r;
        cr = r;
    }

    const float cx = (float)canvas_w * 0.5f;
    const float cy = (float)canvas_h * 0.5f;
    /* White circle stays bright & crisp even while pulling the Siri wave! */
    const float fill_alpha    = morphed ? (pressed ? 0.28f : 0.18f)
                                        : (pressed ? 0.94f : 0.82f);
    const float rim_width     = morphed ? 2.4f : 2.2f;
    const float rim_alpha     = morphed ? (pressed ? 0.96f : 0.90f) : 0.98f;
    const float shadow_alpha  = morphed ? 0.42f : 0.50f;
    const float shadow_spread = 4.5f;
    const float inv_max_b     = 1.0f / (fmaxf(bx, by) + 1.0f);

    const bool has_siri = (bloom > 0.015f);
    const bool has_wake = (wake > 0.005f && wake < 0.995f);

    /* Siri chromatic wave stretches OUT of the white orb IN THE PULL DIRECTION (+dir)! */
    const float tail_len = 26.0f + 78.0f * bloom;
    siri_params_t sp;
    sp.bloom     = bloom;
    sp.wake      = wake;
    sp.dir_x     = dir_x;
    sp.dir_y     = dir_y;
    sp.inv_l0    = 1.0f / (0.56f * tail_len);
    sp.inv_l1    = 1.0f / (0.48f * tail_len);
    sp.inv_l2    = 1.0f / (0.52f * tail_len);
    sp.inv_spine = 1.0f / (0.78f * tail_len);
    /* Wave emerges seamlessly from the white orb at u=0 and stretches forward along +dir */
    sp.u0        = +0.20f * tail_len + 3.5f * sinf(phase);
    sp.u1        = +0.38f * tail_len + 3.0f * cosf(phase * 1.19f + 0.85f);
    sp.u2        = +0.54f * tail_len + 4.0f * sinf(phase * 0.87f + 2.05f);
    sp.u_spine   = +0.36f * tail_len;
    sp.amp0      = (7.5f + 17.5f * bloom) * (0.88f + 0.12f * cosf(phase * 1.3f));
    sp.amp1      = (6.5f + 16.0f * bloom) * (0.88f + 0.12f * sinf(phase * 1.5f + 0.4f));
    sp.amp2      = (6.8f + 16.5f * bloom) * (0.88f + 0.12f * cosf(phase * 1.1f + 0.9f));
    sp.siri_v_limit = fmaxf(sp.amp0, fmaxf(sp.amp1, sp.amp2)) + 7.5f;
    sp.cov_scale = 0.86f * bloom + 0.14f;
    sp.aura_gain = 0.34f * bloom;

    /* Concentric Siri wake-up ripple rings expanding outward from the white circle */
    const float w_ease = 1.0f - (1.0f - wake) * (1.0f - wake);
    const float w_fade = 1.0f - smoothstepf(0.18f, 1.0f, wake);
    sp.r_w0 = 14.0f + 50.0f * w_ease;
    sp.r_w1 = 12.0f + 38.0f * w_ease;
    sp.r_w2 = 10.0f + 26.0f * w_ease;
    sp.a_w0 = 0.90f * w_fade;
    sp.a_w1 = 0.86f * (1.0f - smoothstepf(0.28f, 1.0f, wake));
    sp.a_w2 = 0.82f * (1.0f - smoothstepf(0.38f, 1.0f, wake));
    sp.wake_max_r = sp.r_w0 + 12.0f;

    const float u_lo = fminf(fminf(sp.u0 - 0.56f * tail_len, sp.u1 - 0.48f * tail_len),
                             fminf(sp.u2 - 0.52f * tail_len, sp.u_spine - 0.78f * tail_len)) - 1.5f;
    const float u_hi = fmaxf(fmaxf(sp.u0 + 0.56f * tail_len, sp.u1 + 0.48f * tail_len),
                             fmaxf(sp.u2 + 0.52f * tail_len, sp.u_spine + 0.78f * tail_len)) + 1.5f;

    const float cos_p = cosf(phase);
    const float sin_p = sinf(phase);

    const float head_ext_x = bx + shadow_spread + 2.0f;
    const float head_ext_y = by + shadow_spread + 2.0f;
    int head_x0 = (int)floorf(cx - head_ext_x);
    int head_x1 = (int)ceilf(cx + head_ext_x);
    if (head_x0 < 0) head_x0 = 0;
    if (head_x1 >= canvas_w) head_x1 = canvas_w - 1;

    float ext_x = head_ext_x;
    float ext_y = head_ext_y;
    if (has_wake) {
        if (sp.wake_max_r > ext_x) ext_x = sp.wake_max_r;
        if (sp.wake_max_r > ext_y) ext_y = sp.wake_max_r;
    }
    if (has_siri) {
        float reach = fmaxf(fabsf(u_lo), fabsf(u_hi)) + 2.0f;
        float sx = fabsf(dir_x) * reach + fabsf(dir_y) * sp.siri_v_limit;
        float sy = fabsf(dir_y) * reach + fabsf(dir_x) * sp.siri_v_limit;
        if (sx > ext_x) ext_x = sx;
        if (sy > ext_y) ext_y = sy;
    }
    int y0 = (int)floorf(cy - ext_y);
    int y1 = (int)ceilf(cy + ext_y);
    if (y0 < 0) y0 = 0;
    if (y1 >= canvas_h) y1 = canvas_h - 1;

    /* Zero rows above and below the active Y range (zero double-writes inside active rows). */
    if (y0 > 0) memset(buf, 0, (size_t)stride_bytes * (size_t)y0);
    if (y1 + 1 < canvas_h) {
        memset(buf + (size_t)(y1 + 1) * (size_t)stride_bytes, 0,
               (size_t)stride_bytes * (size_t)(canvas_h - 1 - y1));
    }

    int dirty_x0 = canvas_w, dirty_x1 = -1;
    for (int py = y0; py <= y1; py++) {
        uint32_t *row = (uint32_t *)(buf + (size_t)py * (size_t)stride_bytes);
        float dy = ((float)py + 0.5f) - cy;
        float ady = fabsf(dy);
        bool in_head_y = (ady <= head_ext_y);

        /* Compute exact rotated scanline X-span [rx0..rx1] for this row! */
        int rx0 = canvas_w, rx1 = -1;
        if (in_head_y) {
            rx0 = head_x0;
            rx1 = head_x1;
        }
        if (has_wake && ady <= sp.wake_max_r) {
            float wx = sqrtf(sp.wake_max_r * sp.wake_max_r - dy * dy);
            int wx0 = (int)floorf(cx - wx);
            int wx1 = (int)ceilf(cx + wx);
            if (wx0 < 0) wx0 = 0;
            if (wx1 >= canvas_w) wx1 = canvas_w - 1;
            if (wx0 < rx0) rx0 = wx0;
            if (wx1 > rx1) rx1 = wx1;
        }
        if (has_siri) {
            float xlo = -cx, xhi = (float)canvas_w - cx;
            clip_scanline_interval(dir_x,  dy * dir_y, u_lo, u_hi, &xlo, &xhi);
            clip_scanline_interval(-dir_y, dy * dir_x, -sp.siri_v_limit, sp.siri_v_limit, &xlo, &xhi);
            if (xlo <= xhi) {
                int sx0 = (int)floorf(cx + xlo - 0.5f);
                int sx1 = (int)ceilf(cx + xhi - 0.5f);
                if (sx0 < 0) sx0 = 0;
                if (sx1 >= canvas_w) sx1 = canvas_w - 1;
                if (sx0 <= sx1) {
                    if (sx0 < rx0) rx0 = sx0;
                    if (sx1 > rx1) rx1 = sx1;
                }
            }
        }

        if (rx0 > rx1) {
            memset(row, 0, (size_t)canvas_w * 4u);
            continue;
        }
        if (rx0 < dirty_x0) dirty_x0 = rx0;
        if (rx1 > dirty_x1) dirty_x1 = rx1;

        /* Zero only the transparent prefix & suffix of this row. */
        if (rx0 > 0) memset(row, 0, (size_t)rx0 * 4u);
        if (rx1 + 1 < canvas_w) memset(row + rx1 + 1, 0, (size_t)(canvas_w - 1 - rx1) * 4u);

        int px = rx0;
#if CURSOR_HAVE_NEON
        /* Pure 4-pixel-wide ARMv7 NEON path for Siri pull wave outside pointer head! */
        if (has_siri && !has_wake) {
            int left_end = in_head_y ? ((head_x0 - 1 < rx1) ? (head_x0 - 1) : rx1) : rx1;
            int neon_end = px + ((left_end - px + 1) & ~3) - 1;
            if (neon_end >= px) {
                render_siri_span_neon(row, px, neon_end, dy, cx, &sp);
                px = neon_end + 1;
            }
            int mid_end = in_head_y ? ((head_x1 < rx1) ? head_x1 : rx1) : rx1;
            for (; px <= mid_end; px++) {
                float dx = ((float)px + 0.5f) - cx;
                float adx = fabsf(dx);
                bool in_head = in_head_y && (px >= head_x0 && px <= head_x1);
                row[px] = render_pixel_scalar(dx, dy, adx, ady, true, false, in_head, &sp,
                                              morphed, pressed, bx, by, cr,
                                              fill_alpha, rim_width, rim_alpha,
                                              shadow_alpha, shadow_spread,
                                              cos_p, sin_p, inv_max_b);
            }
            if (px <= rx1) {
                int r_neon_end = px + ((rx1 - px + 1) & ~3) - 1;
                if (r_neon_end >= px) {
                    render_siri_span_neon(row, px, r_neon_end, dy, cx, &sp);
                    px = r_neon_end + 1;
                }
            }
        }
#endif
        for (; px <= rx1; px++) {
            float dx = ((float)px + 0.5f) - cx;
            float adx = fabsf(dx);
            bool in_head = in_head_y && (px >= head_x0 && px <= head_x1);
            row[px] = render_pixel_scalar(dx, dy, adx, ady, has_siri, has_wake, in_head, &sp,
                                          morphed, pressed, bx, by, cr,
                                          fill_alpha, rim_width, rim_alpha,
                                          shadow_alpha, shadow_spread,
                                          cos_p, sin_p, inv_max_b);
        }
    }

    if (out_dirty_rect) {
        if (dirty_x0 <= dirty_x1) {
            out_dirty_rect[0] = dirty_x0;
            out_dirty_rect[1] = y0;
            out_dirty_rect[2] = dirty_x1 - dirty_x0 + 1;
            out_dirty_rect[3] = y1 - y0 + 1;
        } else {
            out_dirty_rect[0] = 0; out_dirty_rect[1] = 0;
            out_dirty_rect[2] = canvas_w; out_dirty_rect[3] = canvas_h;
        }
    }
}

void cursor_overlay_render_rgba_anim(uint8_t *buf, int stride_bytes,
                                     int canvas_w, int canvas_h,
                                     const cursor_state_t *st,
                                     const cursor_anim_t *anim) {
    render_rgba_internal(buf, stride_bytes, canvas_w, canvas_h, st, anim, NULL);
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
        anim->wake = 0.0f;
        return false;
    }

    float dt = (*last_anim_ms == 0u || now <= *last_anim_ms)
        ? 0.016f
        : clampf((float)(now - *last_anim_ms) * 0.001f, 0.004f, 0.080f);
    *last_anim_ms = now;

    /* Update wake-up ripples + smoothed velocity & forward Siri pull wave. */
    float prev_wake = anim->wake;
    if (!*last_visible) {
        *prev_x = (int)st->x;
        *prev_y = (int)st->y;
        *vel_x = 0.0f; *vel_y = 0.0f;
        anim->bloom = 0.0f;
        /* Trigger expanding concentric Siri ripples on wake-up (~340 ms)! */
        anim->wake = 0.02f;
    } else {
        if (anim->wake > 0.0f) {
            anim->wake += dt * 2.95f; /* 0.0 -> 1.0 in ~340 ms */
            if (anim->wake >= 1.0f) anim->wake = 0.0f;
        }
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
            /* Exponential velocity decay when finger slows/stops (~160 ms smooth settle). */
            float decay = 1.0f - clampf(dt * 9.5f, 0.0f, 0.85f);
            *vel_x *= decay;
            *vel_y *= decay;
        }
    }

    float speed = sqrtf((*vel_x) * (*vel_x) + (*vel_y) * (*vel_y));
    float target_bloom = ((st->flags & (CURSOR_FLAG_PRESSED | CURSOR_FLAG_MORPHED)) != 0)
        ? 0.0f
        : smoothstepf(45.0f, 900.0f, speed);

    /* Fast attack when starting to pull, silky spring settle when stopping. */
    float rate = (target_bloom > anim->bloom) ? 22.0f : 10.5f;
    float prev_bloom = anim->bloom;
    anim->bloom += (target_bloom - anim->bloom) * clampf(dt * rate, 0.0f, 1.0f);
    if (anim->bloom < 0.012f && target_bloom < 0.012f) anim->bloom = 0.0f;

    if (speed > 25.0f) {
        float nx = (*vel_x) / speed;
        float ny = (*vel_y) / speed;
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

    bool wake_active = (anim->wake > 0.005f) || (prev_wake > 0.005f);
    bool animating = (anim->bloom > 0.012f) || (prev_bloom > 0.012f) || wake_active;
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
            int dirty[4] = { 0, 0, CURSOR_CANVAS_W, CURSOR_CANVAS_H };
            render_rgba_internal(pixels, stride, CURSOR_CANVAS_W, CURSOR_CANVAS_H, st, anim, dirty);
            /* Always post full canvas when transitioning out of ripple/bloom so old outer pixels clear cleanly. */
            int post_rect[4] = { 0, 0, CURSOR_CANVAS_W, CURSOR_CANVAS_H };
            g_scr.post_window(g_win, buffers[0], 1, post_rect, 0);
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
    return (anim->bloom > 0.012f) || (anim->wake > 0.005f);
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

    cursor_anim_t anim = { 0.0f, 1.0f, 0.0f, 0.0f, 0.0f };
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
