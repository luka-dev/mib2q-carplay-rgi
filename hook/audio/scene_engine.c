/* scene_engine.c — the scene upmix renderer in C (variant J): scene_engine_init / reset / set_mask /
 * clear_mask / frame / push / flush of scene_engine.h, the port of _engine() (per-frame algorithm) and
 * SceneStream (block driver) of tools/stereo-upmix-render/scene_upmix.py, on top of scene_engine_math.c
 * (helpers, tables, FFT) and scene_clusters.c (StageClusters).
 *
 * C99 (gnu99), float32 only, no FMA (host: -ffp-contract=off), no allocation after init, no other hook
 * file. The Python's order of operations is kept (numpy evaluates a * b * c * d left to right); every
 * generator local of _engine() that persists is a field of struct scene_state; the per-bin eigen
 * decompositions are evaluated bin by bin inside the output loop (the same pure per-element function, so
 * the values are identical) to keep the frame's stack scratch at ~16 KB.
 * Golden tests: tools/stereo-upmix-render/port/test_engine.py (stream_spatial.npz, stream_mask.npz).
 *
 * Mask timing (scene_engine_set_mask): the installed row applies to every frame computed after the call
 * until the next call. Frame t is computed as soon as t * SCENE_HOP input samples have been pushed, so
 * the Python's inst_mask[(t * H) // 512] is reproduced exactly when row r is installed after
 * 512 r - 256 and before 512 r samples have been pushed (test_engine.py splits its blocks there); a
 * caller that pushes 256-sample chunks installs row r before the chunk that starts at 512 r - 256.
 */
#include "scene_engine.h"   /* before <math.h>: the QNX 6.5 math.h sets GCC's _SIZE_T guard without the typedef */
#include "scene_clusters.h"
#include "scene_simd.h"
#include <math.h>
#include <string.h>
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define SCENE_ENGINE_NEON 1      /* window / overlap-add four samples per step; the scalar tail is the same arithmetic */
#else
#define SCENE_ENGINE_NEON 0
#endif

#define SCENE_PI 3.14159265358979323846f

/* ----------------------------------------------------------------------------- small helpers */
/* |atan2(im, re)| <= theta  <=>  re >= |C| cos(theta) (|C| = 0 counts as inside, like atan2(0, 0) = 0), squared
 * on the side where both have the sign of cos(theta): the group eligibility gate without atan2f. */
static int angle_within(float re, float im, float cos_t)
{
    const float r2 = re * re, m2 = re * re + im * im, c2 = cos_t * cos_t;
    if (cos_t >= 0.0f) return re >= 0.0f && r2 >= c2 * m2;
    return re >= 0.0f || r2 <= c2 * m2;
}
static int round_half_even(float x)                                             /* np.round, x >= 0 */
{
    int i = (int)x;
    float d = x - (float)i;
    if (d > 0.5f || (d == 0.5f && (i & 1))) i++;
    return i;
}

/* ----------------------------------------------------------------------------- init */
/* side-layer gain per bin (ambient gain, high-pass, optional low-pass): from init() and set_tuning() */
static void scene_side_shape(struct scene_state *s)
{
    const struct scene_config *cfg = &s->cfg;
    int k;

    for (k = 0; k < SCENE_BINS; k++) {
        float f = s->freqs[k];
        int lowmid = f >= 250.0f && f < 680.0f;
        s->GA[k] = (lowmid ? cfg->ambient_gain_lowmid : cfg->ambient_gain) * s->hp[k];
        if (cfg->side_lp_hz > 0.0f)
            s->GA[k] = s->GA[k] * (1.0f - scene_smoothstep(f, cfg->side_lp_hz, 1.4f * cfg->side_lp_hz));
    }
}

void scene_engine_set_tuning(struct scene_state *s, float alpha, float inst_alpha, float duck_depth, float side_lp_hz)
{
    s->cfg.alpha = alpha;
    s->cfg.inst_alpha = inst_alpha;
    s->cfg.duck_depth = duck_depth;
    if (s->cfg.side_lp_hz != side_lp_hz) {
        s->cfg.side_lp_hz = side_lp_hz;
        scene_side_shape(s);
    }
}

int scene_engine_init(struct scene_state *s, const struct scene_config *cfg)
{
    const int N = SCENE_NFFT, H = SCENE_HOP;
    float air_lin;
    int k, d;

    memset(s, 0, sizeof *s);
    s->cfg = *cfg;
    if (cfg->n_fft != N || cfg->hop != H || !cfg->erb_pool || (!cfg->cluster && cfg->unmix))
        return -1;
    s->F = SCENE_BINS;
    s->G = scene_erb_groups(SCENE_BINS, N, s->group, s->group_freq, s->group_count);
    if (s->G > SCENE_GROUPS_MAX) return -1;
    for (k = 0; k < s->G; k++)
        s->group_octave[k] = logf(s->group_freq[k] / 440.0f) * 1.44269504f;
    for (k = 0; k < SCENE_BINS; k++)
        s->freqs[k] = (float)k * (float)SCENE_SR / (float)N;                    /* exact in float32 */
    for (k = 0; k < N; k++)                                                     /* sine window of stft()/istft() */
        s->window[k] = sinf(SCENE_PI * ((float)k + 0.5f) / (float)N);

    s->a_s    = scene_ema_alpha(cfg->tau_stats_ms, H);
    s->a_fast = scene_ema_alpha(cfg->tau_fast_ms, H);
    s->a_dir  = scene_ema_alpha(cfg->tau_dir_ms, H);
    s->a_slow = scene_ema_alpha(cfg->tau_slow_ms, H);
    s->a_rel  = scene_ema_alpha(cfg->release_ms, H);
    s->a_env  = scene_ema_alpha(cfg->wide_env_tau_ms, H);
    s->a_iatt = scene_ema_alpha(cfg->inst_attack_ms, H);
    s->a_irel = scene_ema_alpha(cfg->inst_release_ms, H);
    s->a_long = cfg->inst_long_tau_s > 0.0f ? scene_ema_alpha(cfg->inst_long_tau_s * 1000.0f, H) : 0.0f;
    s->a_datt = scene_ema_alpha(cfg->duck_attack_ms, H);
    s->a_vatt = s->a_datt;
    s->a_drel = scene_ema_alpha(cfg->duck_release_ms, H);
    s->a_anc_meas = scene_ema_alpha(1000.0f, H);
    s->a_anc_att  = scene_ema_alpha(300.0f, H);
    s->a_anc_rel  = scene_ema_alpha(2000.0f, H);
    s->theta_max = cfg->theta_max_deg * (SCENE_PI / 180.0f);                   /* np.deg2rad */
    s->cos_theta_max = cosf(s->theta_max);                                     /* the group gate compares cosines, not angles */

    /* band shaping */
    air_lin = expf((cfg->air_db / 20.0f) * 2.302585092994046f);                /* 10 ** (air_db / 20); the C has no "None" = off, air_db <= -200 is off enough */
    for (k = 0; k < SCENE_BINS; k++) {
        float f = s->freqs[k];
        s->hp[k] = scene_smoothstep(f, cfg->hp_hz, cfg->hp_hz + 60.0f);
        s->air[k] = air_lin * scene_smoothstep(f, 2000.0f, 2500.0f);
        /* clear_512 height band shaping: matches J525 R276/R277 (HP 500 Hz) + R220/R221 (HP 870 Hz)
         * with gentle upper shelf + adaptive HF taper and warm 500-2500 Hz diffuse canopy band. */
        s->ht_hp_base[k]  = scene_smoothstep(f, 500.0f, 900.0f) *
                            (1.0f + 0.10f * scene_smoothstep(f, 2000.0f, 6000.0f));
        s->ht_hf_taper[k] = scene_smoothstep(f, 2500.0f, 5000.0f);
        s->ht_warm_lo[k]  = 1.0f - scene_smoothstep(f, 1800.0f, 2800.0f);
        s->ht_air[k]      = 0.28f * scene_smoothstep(f, 2000.0f, 4000.0f);
        s->same_sign[k] = f <= cfg->same_sign_below_hz;
        s->anc_band[k] = (f >= 600.0f) + (f >= 1900.0f);
        /* per-bin eligibility exponent: gamma_lo below the split when > 0, else gamma (1 = no sharpening) */
        s->gamma_vec[k] = cfg->inst_gamma_lo > 0.0f ? (f < cfg->inst_gamma_split_hz ? cfg->inst_gamma_lo : cfg->inst_gamma)
                                                    : cfg->inst_gamma;
    }
    scene_side_shape(s);
    if (cfg->decorrelate_ambient) {
        scene_phase_table(SCENE_BINS, (uint32_t)cfg->seed, +1.0f, s->phL);
        scene_phase_table(SCENE_BINS, (uint32_t)cfg->seed, -1.0f, s->phR);
        scene_phase_table(SCENE_BINS, (uint32_t)cfg->seed + 211u, +1.0f, s->phHL);
        scene_phase_table(SCENE_BINS, (uint32_t)cfg->seed + 211u, -1.0f, s->phHR);
    } else {
        for (k = 0; k < SCENE_BINS; k++) {
            s->phL[k].re = 1.0f; s->phL[k].im = 0.0f; s->phR[k] = s->phL[k];
            s->phHL[k] = s->phL[k]; s->phHR[k] = s->phL[k];
        }
    }
    /* keep the low band in phase (no scramble where the pair is same-sign) */
    for (k = 0; k < SCENE_BINS; k++)
        if (s->same_sign[k]) { s->phL[k].re = 1.0f; s->phL[k].im = 0.0f; s->phR[k] = s->phL[k]; }

    /* signed rear/front delay; Python round() is half-even, +0.5 truncation differs only at an exact .5 */
    d = (int)(fabsf(cfg->rear_delay_ms) * ((float)SCENE_SR / 1000.0f) + 0.5f);
    if (d > SCENE_DELAY_MAX) return -1;
    s->dlen = d;
    s->delay_rear = cfg->rear_delay_ms > 0.0f ? d : 0;
    s->delay_front = cfg->rear_delay_ms < 0.0f ? d : 0;
    s->blen = 0;
    if (cfg->bleed_cancel > 0.0f) {
        s->blen = (int)(cfg->bleed_cancel_offset_ms * ((float)SCENE_SR / 1000.0f) + 0.5f);
        if (s->blen < 0) s->blen = 0;
        if (s->blen > SCENE_DELAY_MAX) return -1;
    }
    s->tx_scale = 1.0f;
    s->centre_scale = 1.0f;
    s->gate_on = 1;                                             /* the section gate (caller may disable; see reset_state) */
    s->early_gate_on = 1;                                       /* clear_512 confirmed 304 ms early reopen when split vocal active */
    s->height_use_trunk_voc = 0;                                /* default split-H; 1 selects trunk-H replay A/B */
    for (k = 0; k < SCENE_BINS + 3; k++) s->tx_top[k] = 1.0f;       /* the caller shapes it (stereo_upmix.c) */
    scene_rfft1024(s->window, s->XL, s->fft_scratch);                          /* builds the FFT tables before the audio thread */
    scene_engine_reset_state(s);
    return 0;
}

void scene_engine_reset_state(struct scene_state *s)
{
    /* everything from the per-bin statistics to the scratch is state; the delay geometry sits in it */
    const int dlen = s->dlen, delay_rear = s->delay_rear, delay_front = s->delay_front, blen = s->blen;

    memset(s->PL, 0, sizeof *s - offsetof(struct scene_state, PL));
    if (s->cfg.cluster)
        scene_clusters_init(&s->clusters, &s->cfg, (float)SCENE_HOP / (float)SCENE_SR);
    /* streaming: the pad (n_fft zeros before the signal) is already in the ring; frame 0 covers it */
    s->in_head = SCENE_NFFT;
    s->in_count = SCENE_NFFT;
    s->next_frame = 0;
    s->dlen = dlen;
    s->delay_rear = delay_rear;
    s->delay_front = delay_front;
    s->blen = blen;
    s->anchor[0] = s->anchor[1] = s->anchor[2] = 1.0f;
    s->ht_copy_keep = 1.0f;
    s->mask_conf = 1.0f;
    /* the section gate (centre_vocal): the memset above cleared it like every smoother; the derived
     * constants are rebuilt and it starts open and idle, seeded from the first control.  gate_on sits
     * before PL on purpose: a caller-set switch that survives a reset (like centre_scale). */
    s->a_gate = scene_ema_alpha(SCENE_GATE_TAU_MS, (int)SCENE_HOP);
    s->gate_g = 1.0f; s->gate_state = 1; s->gate_cnt = 0; s->e_dif = 0.0f; s->e_sum = 0.0f;
    s->gate_enter = (int)(SCENE_GATE_ENTER_S * (float)SCENE_SR / (float)SCENE_HOP);
    s->gate_leave = (int)(SCENE_GATE_LEAVE_S * (float)SCENE_SR / (float)SCENE_HOP);
    s->gate_slew = (float)SCENE_HOP / (SCENE_GATE_FADE_S * (float)SCENE_SR);
}

void scene_engine_reset(struct scene_state *s)
{
    s->pending_reset = 1;
}

void scene_engine_set_vocal_attack_ms(struct scene_state *s, float ms)
{
    if (s && isfinite(ms) && ms >= 0.0f && ms <= 300.0f)
        s->a_vatt = scene_ema_alpha(ms, SCENE_HOP);
}

/* ----------------------------------------------------------------------------- masks */
void scene_engine_clear_mask(struct scene_state *s)
{
    s->have_mask = 0;
    s->have_voc = 0;
    s->have_voc_split = 0;
    s->probe_hold = 0;
    s->probe_hops_left = 0;
    s->centre_on = 0;
    s->voc_band = 0.0f;
    /* off = the smoothers of a stream that never had a mask: the next set_mask starts them from 0 */
    memset(s->e_inst, 0, sizeof s->e_inst);
    memset(s->e_long, 0, sizeof s->e_long);
    memset(s->d_prot, 0, sizeof s->d_prot);
    memset(s->e_voc, 0, sizeof s->e_voc);
    memset(s->e_voc_gate, 0, sizeof s->e_voc_gate);
    memset(s->e_voc_c, 0, sizeof s->e_voc_c);
    s->e_split_band = 0.0f;
    /* the gate is centre state like e_voc: without rows it is inert, and the next stream re-seeds */
    s->gate_g = 1.0f; s->gate_state = 1; s->gate_cnt = 0; s->e_dif = 0.0f; s->e_sum = 0.0f;
    s->gate_seeded = 0;
    s->mask_conf = 1.0f;
}

void scene_engine_set_mask(struct scene_state *s, const float *elig, const float *prot, int mask_bins)
{
    int i;
    if ((!elig && !prot) || mask_bins < 1 || mask_bins > SCENE_MASK_BINS_MAX) {
        scene_engine_clear_mask(s);
        return;
    }
    if (mask_bins != s->mask_bins) {
        /* bin -> nearest mask bin: np.round(freqs / (SR / inst_mask_nfft)) clipped to the row, half-even
         * (on the 512-point grid every odd bin sits exactly on a .5) */
        float step = (float)SCENE_SR / (float)s->cfg.inst_mask_nfft;
        s->mask_bins = mask_bins;
        for (i = 0; i < SCENE_BINS; i++) {
            int m = round_half_even(s->freqs[i] / step);
            s->mbin[i] = m < mask_bins - 1 ? m : mask_bins - 1;
        }
    }
    for (i = 0; i < mask_bins; i++) {
        s->elig_row[i] = elig ? elig[i] : 1.0f - prot[i];
        s->prot_row[i] = prot ? prot[i] : 1.0f - elig[i];
    }
    s->have_mask = 1;
}

void scene_engine_set_vocal(struct scene_state *s, const float *voc, const float *oth, const float *own,
                            int mask_bins, float frac)
{
    int i;
    s->centre_frac = frac > 0.0f ? (frac < 1.0f ? frac : 1.0f) : 0.0f;
    s->have_voc = voc && s->have_mask && mask_bins > 0 && mask_bins <= SCENE_MASK_BINS_MAX &&
                  mask_bins == s->mask_bins;
    if (s->have_voc) {
        /* Plain vocal delivery must never retain a stale split row; paired callers
         * immediately follow with scene_engine_set_vocal_split(), preserving probe_hold. */
        s->have_voc_split = 0;
        s->probe_hops_left = 0;
        for (i = 0; i < mask_bins; i++) {
            s->voc_row[i] = voc[i];
            /* a provider that has not caught up (NULL rows): own = voc keeps the ownership sum at
             * voc <= 1, under SCENE_GATE_SHUT_SUM, so the gate is inert and the move is as before */
            s->oth_row[i] = oth ? oth[i] : 0.0f;
            s->own_row[i] = own ? own[i] : voc[i];
        }
    } else {
        s->have_voc_split = 0;
        s->probe_hold = 0;
        s->probe_hops_left = 0;
        memset(s->e_voc, 0, sizeof s->e_voc);
        memset(s->e_voc_gate, 0, sizeof s->e_voc_gate);
        memset(s->e_voc_c, 0, sizeof s->e_voc_c);
        s->e_split_band = 0.0f;
        s->voc_band = 0.0f;
    }
}

void scene_engine_set_vocal_split(struct scene_state *s, const float *voc_split, int mask_bins, int probe_fresh)
{
    int i;
    if (!s || !voc_split || !s->have_voc || mask_bins != s->mask_bins || mask_bins > SCENE_MASK_BINS_MAX) {
        if (s) {
            s->have_voc_split = 0;
            s->probe_hold = 0;
            s->probe_hops_left = 0;
            memset(s->e_voc_c, 0, sizeof s->e_voc_c);
            s->e_split_band = 0.0f;
        }
        return;
    }
    for (i = 0; i < mask_bins; i++) s->voc_split_row[i] = voc_split[i];
    s->have_voc_split = 1;
    if (probe_fresh) {
        s->probe_hops_left = 2;
    } else {
        s->probe_hops_left = 0;
        s->probe_hold = 0;
    }
}

void scene_engine_clear_vocal_probe(struct scene_state *s)
{
    if (!s) return;
    s->probe_hops_left = 0;
    s->probe_hold = 0;
}

/* ----------------------------------------------------------------------------- one frame (_engine loop body)
 * Four bins per step on the scene_simd.h lanes (NEON, or the bit-identical scalar fallback): the three EMA
 * sets, the bounded slow pan, the holds, the output stage (long-averaged direction, unmix / transfer,
 * semantic stage, ambient pair). The per-frame SoA intermediates (PN, PS of the 43 ms statistics, the
 * membership outputs, the effective unmix pan) live in fft_scratch[0, 4N), 16-byte aligned: that block is
 * free between the forward and the inverse transforms of push_chunk and unused by the frame-level tests.
 * The 513th bin is a one-lane quad (n lanes loaded, n lanes stored). The group-level statistics (134 ERB
 * groups) go through the public array functions of scene_engine_math.c, which run the same kernels. */
#define SCENE_BINS4 ((SCENE_BINS + 3) & ~3)                       /* 516: bins rounded up to whole quads */
typedef char scene_scratch_fits[6 * SCENE_BINS4 + 4 <= 4 * SCENE_NFFT ? 1 : -1];

struct frame_scratch { float *PN, *PS, *w_member, *q_b, *a_scale, *pc_eff; };   /* [SCENE_BINS4] each */
struct frame_ctx { int unmix, inst_on, prot_on, gamma_on; float eps_bin, m, m_raw; };

/* statistics: 43 ms (Wiener scalar, slow pan), 8 ms (fast pan), 300 ms (direction); *bmax folds max(fPL + fPR) */
static inline void stats_quad(struct scene_state *s, const scene_cpx *XL, const scene_cpx *XR, int k, int n, int first, scene_v4 *bmax)
{
    scene_v4 Lr, Li, Rr, Ri, iL, iR, iCr, iCi, fsum;
    v4_ld2_n((const float *)(XL + k), n, &Lr, &Li);
    v4_ld2_n((const float *)(XR + k), n, &Rr, &Ri);
    iL = v4_add(v4_mul(Lr, Lr), v4_mul(Li, Li));                /* |L|^2, |R|^2 */
    iR = v4_add(v4_mul(Rr, Rr), v4_mul(Ri, Ri));
    iCr = v4_add(v4_mul(Lr, Rr), v4_mul(Li, Ri));               /* conj(L) * R */
    iCi = v4_sub(v4_mul(Lr, Ri), v4_mul(Li, Rr));
    if (first) {                                                /* initialise from the first frame (no cold burst) */
        v4_st_n(s->PL + k, iL, n);  v4_st_n(s->PR + k, iR, n);  v4_st2_n((float *)(s->C + k), iCr, iCi, n);
        v4_st_n(s->fPL + k, iL, n); v4_st_n(s->fPR + k, iR, n); v4_st2_n((float *)(s->fC + k), iCr, iCi, n);
        v4_st_n(s->dPL + k, iL, n); v4_st_n(s->dPR + k, iR, n); v4_st2_n((float *)(s->dC + k), iCr, iCi, n);
        fsum = v4_add(iL, iR);
    } else {
        const scene_v4 as = v4_s(s->a_s), af = v4_s(s->a_fast), ad = v4_s(s->a_dir);
        scene_v4 pl, pr, cr, ci;
        pl = v4_ema(v4_ld_n(s->PL + k, n), as, iL);
        pr = v4_ema(v4_ld_n(s->PR + k, n), as, iR);
        v4_ld2_n((const float *)(s->C + k), n, &cr, &ci);
        cr = v4_ema(cr, as, iCr);
        ci = v4_ema(ci, as, iCi);
        v4_st_n(s->PL + k, pl, n); v4_st_n(s->PR + k, pr, n); v4_st2_n((float *)(s->C + k), cr, ci, n);
        pl = v4_ema(v4_ld_n(s->fPL + k, n), af, iL);
        pr = v4_ema(v4_ld_n(s->fPR + k, n), af, iR);
        v4_ld2_n((const float *)(s->fC + k), n, &cr, &ci);
        cr = v4_ema(cr, af, iCr);
        ci = v4_ema(ci, af, iCi);
        v4_st_n(s->fPL + k, pl, n); v4_st_n(s->fPR + k, pr, n); v4_st2_n((float *)(s->fC + k), cr, ci, n);
        fsum = v4_add(pl, pr);
        pl = v4_ema(v4_ld_n(s->dPL + k, n), ad, iL);
        pr = v4_ema(v4_ld_n(s->dPR + k, n), ad, iR);
        v4_ld2_n((const float *)(s->dC + k), n, &cr, &ci);
        cr = v4_ema(cr, ad, iCr);
        ci = v4_ema(ci, ad, iCi);
        v4_st_n(s->dPL + k, pl, n); v4_st_n(s->dPR + k, pr, n); v4_st2_n((float *)(s->dC + k), cr, ci, n);
    }
    *bmax = v4_sel(v4_gt(fsum, *bmax), fsum, *bmax);           /* exact max: order-free */
}

/* energy-weighted slow pan per bin with a BOUNDED weight: one loud hop (cross terms of two coherent sources
 * at one frequency) must not move the estimate faster than tau_slow allows. Also leaves the 43 ms P_N / P_S
 * of the quad in the scratch for the output stage. */
static inline void slowpan_quad(struct scene_state *s, const struct frame_scratch *sc, int k, int n, float eps_bin)
{
    const scene_v4 pl = v4_ld_n(s->PL + k, n), pr = v4_ld_n(s->PR + k, n), a_slow = v4_s(s->a_slow);
    scene_v4 cr, ci, pn, Rt, p_cr, e_cr, pbn, pbd, wgt;
    scene_m4 valid;
    v4_ld2_n((const float *)(s->C + k), n, &cr, &ci);
    v4_decompose_pn(pl, pr, cr, ci, &pn, &Rt);
    v4_st(sc->PN + k, pn);                                      /* padded scratch: whole quads */
    v4_st(sc->PS + k, Rt);
    v4_centre_removed_pan(pl, pr, cr, eps_bin, v4_mul(v4_s(1.5f), pn), &p_cr, &e_cr, &valid);
    pbn = v4_ld_n(s->pb_num + k, n);
    pbd = v4_ld_n(s->pb_den + k, n);
    wgt = v4_min(e_cr, v4_add(v4_mul(v4_s(2.0f), pbd), v4_s(eps_bin)));
    pbn = v4_ema(pbn, a_slow, v4_mul(wgt, p_cr));
    pbd = v4_ema(pbd, a_slow, wgt);
    v4_st_n(s->pb_num + k, pbn, n);
    v4_st_n(s->pb_den + k, pbd, n);
    v4_st_n(s->p_slow_bin + k, v4_div(pbn, v4_add(pbd, v4_s(1e-12f))), n);
}

/* permission opens with the dwell/ramp, releases slowly (protection is algebraic, §13.2-2); the place's
 * image, alpha scale and pan are held together with the membership; the effective unmix pan of the bin is
 * its own slow pan where it is a member (fresh), the held place pan otherwise */
static inline void holds_quad(struct scene_state *s, const struct frame_scratch *sc, int k, int n)
{
    const scene_v4 wm = v4_ld(sc->w_member + k), qb = v4_ld(sc->q_b + k), as = v4_ld(sc->a_scale + k);
    const scene_v4 lpc = v4_ld_n(s->clusters.last_pc + k, n), psb = v4_ld_n(s->p_slow_bin + k, n);
    scene_v4 wh = v4_ld_n(s->w_hold + k, n), qh = v4_ld_n(s->q_hold + k, n);
    scene_v4 ah = v4_ld_n(s->a_hold + k, n), pch = v4_ld_n(s->pc_hold + k, n);
    const scene_m4 fresh = v4_ge(wm, wh);
    wh = v4_sel(fresh, wm, v4_ema(wh, v4_s(s->a_rel), wm));
    qh = v4_sel(fresh, qb, qh);
    ah = v4_sel(fresh, as, ah);
    pch = v4_sel(fresh, lpc, pch);
    v4_st_n(s->w_hold + k, wh, n);
    v4_st_n(s->q_hold + k, qh, n);
    v4_st_n(s->a_hold + k, ah, n);
    v4_st_n(s->pc_hold + k, pch, n);
    v4_st(sc->pc_eff + k, v4_sel(fresh, v4_add(v4_mul(wh, psb), v4_mul(v4_sub(v4_s(1.0f), wh), pch)), pch));
}

/* no clustering: the holds carry this frame's per-bin permission, image and alpha scale (1) */
static inline void nocluster_quad(struct scene_state *s, const struct frame_scratch *sc, int k, int n)
{
    const struct scene_config *cfg = &s->cfg;
    const scene_v4 p = v4_ld_n(s->p_slow_bin + k, n), ap = v4_abs(p);
    v4_st_n(s->w_hold + k, v4_smoothstep(ap, cfg->pan_lo, cfg->pan_hi), n);
    v4_st_n(s->q_hold + k, v4_mul(v4_sign(p), v4_add(v4_s(0.78f), v4_mul(v4_s(0.17f), v4_smoothstep(ap, 0.05f, 0.92f)))), n);
    v4_st_n(s->a_hold + k, v4_s(1.0f), n);
    v4_st(sc->pc_eff + k, v4_ld_n(s->pc_hold + k, n));           /* fresh = 0 (unused: the unmix needs the clusters) */
}

/* e ** gamma lane by lane (QNX 6.5 libm: exp/log instead of powf); gamma 1 = no sharpening, the default */
static inline scene_v4 pow_lanes(scene_v4 e, const float *gamma, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        const float g = gamma[i];
        if (g != 1.0f) {
            const float x = v4_lane(e, i);
            e = v4_setlane(e, i, x > 0.0f ? expf(g * logf(x)) : 0.0f);
        }
    }
    return e;
}

/* smoothstep on [lo, hi] using precomputed 1 / (hi - lo) so ARMv7 NEON avoids four scalar vdiv.f32 per step */
static inline scene_v4 commit_smoothstep(scene_v4 x, float lo, float inv_span)
{
    const scene_v4 t = v4_clip01(v4_mul(v4_sub(x, v4_s(lo)), v4_s(inv_span)));
    return v4_mul(v4_mul(t, t), v4_sub(v4_s(3.0f), v4_mul(v4_s(2.0f), t)));
}

/* per-bin output: the direction (and the fast protection weight) must be the bin's own, otherwise a centred
 * drum bin inside a guitar-dominated group is projected onto the guitar's direction and transferred behind.
 * Direction for the residual from the long statistics (tau_dir): ambience exists only relative to an
 * AVERAGED direction (an instantaneous direction makes every bin rank-one). */
static inline void output_quad(struct scene_state *s, const struct frame_scratch *sc, const struct frame_ctx *fc,
                               const scene_cpx *XL, const scene_cpx *XR, const float *wide, int k, int n)
{
    const struct scene_config *cfg = &s->cfg;
    const scene_v4 one = v4_s(1.0f), half = v4_s(0.5f), zero = v4_zero(), cold = v4_ld_n(s->cold_bin + k, n);
    /* the transfers (what is taken OUT of the front) fade out above 6 kHz: the top stays with the front
     * tweeters, and the rear has it from the air term, which is a copy.  The ambient layer keeps cold. */
    const scene_v4 coldt = v4_mul(cold, v4_ld_n(s->tx_top + k, n));
    const scene_v4 hp = v4_ld_n(s->hp + k, n);
    scene_v4 Lr, Li, Rr, Ri, dpl, dpr, dcr, dci, pn, Rt, ab, bb, th, pnb, psb, W, sn, cs;
    scene_v4 emr, emi, tr, ti, ur, ui, w_perm, q, alpha_b, w_bin, w_front, D, omD, omDo, a_r, a_f, g_r, cL, cR;
    scene_v4 objLr, objLi, objRr, objRi, subLr, subLi, subRr, subRi, instLr, instLi, instRr, instRi;
    scene_v4 ambLr, ambLi, ambRr, ambRi, ambAirLr, ambAirLi, ambAirRr, ambAirRi, amb_cold;
    scene_v4 phLr, phLi, phRr, phRi, air, GA, rearLr, rearLi, rearRr, rearRi, t1, t2, br, bi;

    v4_ld2_n((const float *)(XL + k), n, &Lr, &Li);
    v4_ld2_n((const float *)(XR + k), n, &Rr, &Ri);
    /* long-averaged direction of the bin itself (a, b, theta) */
    dpl = v4_ld_n(s->dPL + k, n);
    dpr = v4_ld_n(s->dPR + k, n);
    v4_ld2_n((const float *)(s->dC + k), n, &dcr, &dci);
    v4_decompose_pn(dpl, dpr, dcr, dci, &pn, &Rt);
    v4_decompose_ab(dpl, dpr, pn, &ab, &bb);
    th = v4_decompose_theta(dcr, dci, Rt, pn);
    /* 43 ms statistics: the Wiener scalar, object term only */
    pnb = v4_ld(sc->PN + k);
    psb = v4_ld(sc->PS + k);
    W = v4_div(psb, v4_add(v4_add(psb, pnb), v4_s(1e-12f)));
    v4_sincos(th, &sn, &cs);                                    /* e_m = exp(-i th) = (cs, -sn); e_p = exp(+i th) = (cs, sn) */
    emr = v4_mul(cs, ab);                                       /* e_m * ab */
    emi = v4_mul(v4_neg(sn), ab);
    v4_cmul(emr, emi, Rr, Ri, &tr, &ti);
    ur = v4_sub(v4_mul(Lr, bb), tr);                            /* orthogonal residual u = bb L - ab e_m R (no primary) */
    ui = v4_sub(v4_mul(Li, bb), ti);

    w_perm = v4_ld_n(s->w_hold + k, n);
    q = v4_ld_n(s->q_hold + k, n);
    {
        scene_v4 ah = v4_ld_n(s->a_hold + k, n);
        /* INTENSE off-centre placement commitment: admitted places already passed 1.5 s dwell and
         * algebraic centre cancellation (sr == 0 on L == R), but front_floor = 0.20 caps w_hold near
         * mass / (0.20 + mass) ~= 0.30..0.55 on multi-instrument mixes, leaving coherent front copies
         * inside Haas fusion against the 5.2 ms delayed rear doors.  Commit admitted w_perm (capped at
         * 0.92) and moderate-pan a_hold smoothly upward; NORMAL keeps place_commit == 0 bit-for-bit. */
        if (s->place_commit > 0.0f) {
            const scene_v4 pc_amt = v4_s(s->place_commit);
            const scene_v4 wc = v4_mul(v4_s(0.92f), commit_smoothstep(w_perm, 0.08f, 3.84615385f));
            const scene_v4 w_hi = v4_sel(v4_gt(wc, w_perm), wc, w_perm);
            const scene_v4 ah_c = commit_smoothstep(ah, 0.15f, 2.0f);
            const scene_v4 ah_hi = v4_sel(v4_gt(ah_c, ah), ah_c, ah);
            w_perm = v4_ema(w_perm, pc_amt, w_hi);
            ah = v4_ema(ah, pc_amt, ah_hi);
        }
        alpha_b = v4_mul(v4_s(cfg->alpha), ah);
    }
    if (fc->unmix) {
        w_bin = w_perm;                                         /* the centre is removed algebraically; no pan gate needed */
    } else {
        /* fast per-bin pan (tau_fast) for the one-hop protection weight only (its only consumer) */
        const scene_v4 fpl = v4_ld_n(s->fPL + k, n), fpr = v4_ld_n(s->fPR + k, n);
        scene_v4 fcr, fci, fpn, fRt, thf, fPa, fPb, p_bin, w_fast;
        v4_ld2_n((const float *)(s->fC + k), n, &fcr, &fci);
        v4_decompose_pn(fpl, fpr, fcr, fci, &fpn, &fRt);
        thf = v4_decompose_theta(fcr, fci, fRt, fpn);
        fPa = v4_max0(v4_sub(fpl, fpn));
        fPb = v4_max0(v4_sub(fpr, fpn));
        p_bin = v4_div(v4_sub(fPb, fPa), v4_add(v4_add(fPa, fPb), v4_s(fc->eps_bin)));
        w_fast = v4_sel(v4_gt(v4_abs(thf), v4_s(s->theta_max)), zero, v4_smoothstep(v4_abs(p_bin), cfg->pan_lo, cfg->pan_hi));
        w_bin = cfg->fast_protect ? v4_min(w_fast, w_perm) : w_perm;
    }
    w_front = cfg->front_follows_slow ? w_perm : w_bin;
    D = zero;
    if (fc->prot_on) {                                          /* duck D = duck_depth * protect (vocal/bass/drum-dominant cells) */
        scene_v4 dp = v4_ld_n(s->d_prot + k, n);
        if (s->mask_conf > 0.0f) {
            const scene_v4 p_now = v4_clip01(v4_gather_n(s->prot_row, s->mbin + k, n));
            dp = v4_ema(dp, v4_sel(v4_gt(p_now, dp), v4_s(s->a_datt), v4_s(s->a_drel)), p_now);
            v4_st_n(s->d_prot + k, dp, n);
        }
        D = v4_mul(v4_s(cfg->duck_depth), dp);
        if (s->mask_conf < 1.0f) D = v4_mul(D, v4_s(s->mask_conf));
    }
    omD = v4_sub(one, D);
    /* the place transfers may duck deeper (duck_obj_ratio > 1) to keep a protected hard-panned source
     * in front; at the default 1 this is omD */
    omDo = v4_sub(one, v4_min(one, v4_mul(v4_s(cfg->duck_obj_ratio), D)));
    a_r = v4_mul(v4_mul(v4_mul(alpha_b, w_bin), omDo), coldt);
    a_f = v4_mul(v4_mul(v4_mul(alpha_b, w_front), omDo), coldt);
    g_r = cfg->energy_conserving ? v4_conserving(a_r) : a_r;   /* rear gain sqrt(1 - (1 - a)^2) (13.2 item 3) */
    /* object: widened constant-power image per group, coherent, undecorrelated */
    cL = v4_sqrt(v4_mul(v4_sub(one, q), half));
    cR = v4_sqrt(v4_mul(v4_add(one, q), half));
    if (fc->unmix) {
        /* Exact two-source unmix of the bin against the centre: [L;R] = [a_c;b_c]*s + [1;1]/sqrt2 * m.
         * A centred source gives s = 0 sample-exactly for ANY place; the rank-one projection could not. */
        scene_v4 pc = v4_ld(sc->pc_eff + k), a_c, b_c, det, inv, sr, si, e_bin, e_s, scl, objr, obji;
        scene_m4 big;
        pc = v4_sel(v4_gt(v4_abs(pc), v4_s(0.9f)), v4_sign(pc), pc);
        a_c = v4_sqrt(v4_clip01(v4_mul(v4_sub(one, pc), half)));
        b_c = v4_sqrt(v4_clip01(v4_mul(v4_add(one, pc), half)));
        det = v4_sub(a_c, b_c);
        big = v4_gt(v4_abs(det), half);                         /* 1/det, or the Tikhonov floor det/(det^2 + lambda) near the centre: one division */
        inv = v4_div(v4_sel(big, one, det), v4_sel(big, det, v4_add(v4_mul(det, det), v4_s(cfg->unmix_lambda))));
        sr = v4_mul(v4_sub(Lr, Rr), inv);
        si = v4_mul(v4_sub(Li, Ri), inv);
        /* bounded: the place's content can never exceed the bin's own energy */
        e_bin = v4_add(v4_add(v4_mul(Lr, Lr), v4_mul(Li, Li)), v4_add(v4_mul(Rr, Rr), v4_mul(Ri, Ri)));
        e_s = v4_add(v4_add(v4_mul(sr, sr), v4_mul(si, si)), v4_s(1e-18f));
        scl = v4_min(one, v4_sqrt(v4_div(e_bin, e_s)));
        sr = v4_mul(sr, scl);
        si = v4_mul(si, scl);
        objr = v4_mul(v4_mul(sr, g_r), hp);                     /* g_r * s_obj * hp */
        obji = v4_mul(v4_mul(si, g_r), hp);
        objLr = v4_mul(objr, cL); objLi = v4_mul(obji, cL);
        objRr = v4_mul(objr, cR); objRi = v4_mul(obji, cR);
        t1 = v4_mul(sr, a_f);                                   /* leaves the front at the place's pan */
        t2 = v4_mul(si, a_f);
        subLr = v4_mul(v4_mul(t1, a_c), hp); subLi = v4_mul(v4_mul(t2, a_c), hp);
        subRr = v4_mul(v4_mul(t1, b_c), hp); subRi = v4_mul(v4_mul(t2, b_c), hp);
    } else {
        scene_v4 yr, yi, gw, aw, objr, obji, t_r, t_i, xr, xi;
        v4_cmul(v4_mul(cs, bb), v4_mul(v4_neg(sn), bb), Rr, Ri, &tr, &ti);   /* (e_m bb) R */
        yr = v4_add(v4_mul(Lr, ab), tr);                        /* projection on the bin's primary direction */
        yi = v4_add(v4_mul(Li, ab), ti);
        gw = v4_mul(g_r, W);
        aw = v4_mul(a_f, W);
        objr = v4_mul(v4_mul(yr, gw), hp);                      /* g_r * W * y * hp */
        obji = v4_mul(v4_mul(yi, gw), hp);
        t_r = v4_mul(yr, aw);                                   /* a_f * W * y */
        t_i = v4_mul(yi, aw);
        objLr = v4_mul(objr, cL); objLi = v4_mul(obji, cL);
        v4_cmul(v4_mul(objr, cR), v4_mul(obji, cR), cs, sn, &objRr, &objRi);
        subLr = v4_mul(v4_mul(t_r, ab), hp);                    /* leaves the front at the primary's own pan */
        subLi = v4_mul(v4_mul(t_i, ab), hp);
        v4_cmul(v4_mul(t_r, bb), v4_mul(t_i, bb), cs, sn, &xr, &xi);
        subRr = v4_mul(xr, hp);
        subRi = v4_mul(xi, hp);
    }
    /* semantic stage: the instrument part of what is still in front (external eligibility mask), at the cell's own pan */
    instLr = instLi = instRr = instRi = zero;
    if (fc->inst_on) {
        scene_v4 e_now = v4_clip01(v4_gather_n(s->elig_row, s->mbin + k, n)), ei, a_e, g_e;
        scene_v4 remLr, remLi, remRr, remRi, re, se;
        if (s->mask_conf > 0.0f) {
            if (cfg->inst_thresh > 0.0f)
                e_now = v4_clip01(v4_div(v4_sub(e_now, v4_s(cfg->inst_thresh)), v4_s(1.0f - cfg->inst_thresh)));
            if (fc->gamma_on)
                e_now = pow_lanes(e_now, s->gamma_vec + k, n);
            if (cfg->inst_long_tau_s > 0.0f) {                      /* long-term evidence gate */
                const scene_v4 el = v4_ema(v4_ld_n(s->e_long + k, n), v4_s(s->a_long), e_now);
                v4_st_n(s->e_long + k, el, n);
                e_now = v4_mul(e_now, v4_smoothstep(el, cfg->inst_long_lo, cfg->inst_long_hi));
            }
            ei = v4_ld_n(s->e_inst + k, n);
            ei = v4_ema(ei, v4_sel(v4_gt(e_now, ei), v4_s(s->a_iatt), v4_s(s->a_irel)), e_now);
            v4_st_n(s->e_inst + k, ei, n);
        } else {
            ei = v4_ld_n(s->e_inst + k, n);
        }
        /* Keep rear gain re = g_e * ei O(ei) so weak mask residuals are not amplified, while
         * reducing front subtraction to se = 1 - sqrt(1 - re^2) because the unmasked (1 - ei)
         * and residual (1 - a_e)*ei front parts are collinear in the same STFT bin. */
        a_e = v4_mul(v4_mul(v4_mul(v4_s(cfg->inst_alpha), omD), coldt), hp);
        g_e = cfg->energy_conserving ? v4_conserving(a_e) : a_e;
        remLr = v4_sub(Lr, subLr); remLi = v4_sub(Li, subLi);
        remRr = v4_sub(Rr, subRr); remRi = v4_sub(Ri, subRi);
        {
            scene_v4 ei_use = ei;
            /* Off-centre semantic commitment (INTENSE): commit mid-eligibility off-centre bins
             * (43 ms power balance bal = |PL - PR| / (PL + PR)) past the +10 dB rear precedence
             * threshold while tapering strongly coherent centred bins (psi = 2 Re(C) / (PL + PR) -> 1)
             * so centred vocals/drums do not leak behind or drain front_anchor headroom. */
            if (s->place_commit > 0.0f) {
                const scene_v4 pl4 = v4_ld_n(s->PL + k, n), pr4 = v4_ld_n(s->PR + k, n);
                scene_v4 cr4, ci4;
                v4_ld2_n((const float *)(s->C + k), n, &cr4, &ci4);
                {
                    const scene_v4 inv_p = v4_div(one, v4_add(v4_add(pl4, pr4), v4_s(1e-12f)));
                    const scene_v4 bal = v4_mul(v4_abs(v4_sub(pl4, pr4)), inv_p);
                    const scene_v4 psi = v4_mul(v4_mul(v4_s(2.0f), cr4), inv_p);
                    const scene_v4 off_w = commit_smoothstep(bal, 0.20f, 3.84615385f);
                    const scene_v4 ctr_keep = v4_sub(one, v4_mul(v4_s(0.68f), commit_smoothstep(psi, 0.80f, 6.66666651f)));
                    const scene_v4 ei_sharp = v4_mul(v4_s(0.95f), commit_smoothstep(ei, 0.24f, 3.57142854f));
                    const scene_v4 ei_off = v4_sel(v4_gt(ei_sharp, ei), v4_ema(ei, off_w, ei_sharp), ei);
                    const scene_v4 ei_tgt = v4_mul(ei_off, ctr_keep);
                    ei_use = v4_ema(ei, v4_s(s->place_commit), ei_tgt);
                }
            }
            if (s->mask_conf < 1.0f) ei_use = v4_mul(ei_use, v4_s(s->mask_conf));
            re = v4_mul(g_e, ei_use);
        }
        se = cfg->energy_conserving
            ? v4_sub(one, v4_sqrt(v4_max0(v4_sub(one, v4_mul(re, re)))))
            : v4_mul(a_e, s->mask_conf < 1.0f ? v4_mul(ei, v4_s(s->mask_conf)) : ei);
        instLr = v4_mul(remLr, re); instLi = v4_mul(remLi, re);
        instRr = v4_mul(remRr, re); instRi = v4_mul(remRi, re);
        subLr = v4_add(subLr, v4_mul(remLr, se)); subLi = v4_add(subLi, v4_mul(remLi, se));
        subRr = v4_add(subRr, v4_mul(remRr, se)); subRi = v4_add(subRi, v4_mul(remRi, se));
    }
    /* ambient: the residual as the room, decorrelated between Ls and Rs */
    GA = v4_ld_n(s->GA + k, n);
    air = v4_ld_n(s->air + k, n);
    /* On Intense (place_commit > 0), protect the >2 kHz rear air copy from centred vocal sibilants
     * and snare crack using d_prot; Normal and standalone fixtures (place_commit == 0) stay bit-exact. */
    if (s->place_commit > 0.0f && fc->prot_on) {
        scene_v4 dp_air = v4_ld_n(s->d_prot + k, n);
        if (s->mask_conf < 1.0f) dp_air = v4_mul(dp_air, v4_s(s->mask_conf));
        {
            const scene_v4 air_prot = v4_sub(one, v4_mul(v4_s(0.65f), dp_air));
            air = v4_mul(air, v4_ema(one, v4_s(s->place_commit), air_prot));
        }
    }
    v4_ld2_n((const float *)(s->phL + k), n, &phLr, &phLi);
    v4_ld2_n((const float *)(s->phR + k), n, &phRr, &phRi);
    t1 = v4_mul(GA, bb);                                        /* GA * bb * u * (1 - D) */
    ambLr = v4_mul(v4_mul(ur, t1), omD);
    ambLi = v4_mul(v4_mul(ui, t1), omD);
    t2 = v4_mul(GA, v4_neg(ab));                                /* GA * (-ab) * exp(1j th) * u * (1 - D) */
    v4_cmul(v4_mul(cs, t2), v4_mul(sn, t2), ur, ui, &ambRr, &ambRi);
    ambRr = v4_mul(ambRr, omD);
    ambRi = v4_mul(ambRi, omD);
    {
        const scene_m4 ss = m4_flags_n(s->same_sign + k, n);      /* same sign below 550 Hz */
        ambRr = v4_sel(ss, v4_neg(ambRr), ambRr);
        ambRi = v4_sel(ss, v4_neg(ambRi), ambRi);
    }
    /* rear = obj + inst + ((amb + air L) ph) surround amb_cold:
     * amb and air subtract nothing from L/R, so INTENSE decouples them from s->anchor (amb_uncold -> 1)
     * while NORMAL keeps amb_cold == cold bit-for-bit. */
    amb_cold = s->amb_uncold >= 1.0f ? v4_s(fc->m)
        : (s->amb_uncold > 0.0f ? v4_ema(cold, v4_s(s->amb_uncold), v4_s(fc->m)) : cold);
    v4_cmul(ambLr, ambLi, phLr, phLi, &t1, &t2);
    v4_cmul(v4_mul(Lr, air), v4_mul(Li, air), phLr, phLi, &br, &bi);
    ambAirLr = v4_mul(v4_mul(v4_add(t1, br), v4_s(cfg->surround)), amb_cold);
    ambAirLi = v4_mul(v4_mul(v4_add(t2, bi), v4_s(cfg->surround)), amb_cold);
    rearLr = v4_add(v4_add(objLr, instLr), ambAirLr);
    rearLi = v4_add(v4_add(objLi, instLi), ambAirLi);
    v4_cmul(ambRr, ambRi, phRr, phRi, &t1, &t2);
    v4_cmul(v4_mul(Rr, air), v4_mul(Ri, air), phRr, phRi, &br, &bi);
    ambAirRr = v4_mul(v4_mul(v4_add(t1, br), v4_s(cfg->surround)), amb_cold);
    ambAirRi = v4_mul(v4_mul(v4_add(t2, bi), v4_s(cfg->surround)), amb_cold);
    rearRr = v4_add(v4_add(objRr, instRr), ambAirRr);
    rearRi = v4_add(v4_add(objRi, instRi), ambAirRi);
    if (cfg->wide_pair) {
        scene_v4 w_prot = omD;
        if (fc->prot_on) {
            scene_v4 dp_w = v4_ld_n(s->d_prot + k, n);
            if (s->mask_conf < 1.0f) dp_w = v4_mul(dp_w, v4_s(s->mask_conf));
            w_prot = v4_sub(one, dp_w);
        }
        const scene_v4 wg = v4_mul(v4_mul(v4_mul(v4_mul(v4_s(cfg->wide_pair_alpha), v4_gather_n(wide, s->group + k, n)), hp), coldt), w_prot);
        const scene_v4 gr = v4_conserving(wg);
        const scene_v4 remLr = v4_sub(Lr, subLr), remLi = v4_sub(Li, subLi);
        const scene_v4 remRr = v4_sub(Rr, subRr), remRi = v4_sub(Ri, subRi);
        rearLr = v4_add(rearLr, v4_mul(remLr, gr)); rearLi = v4_add(rearLi, v4_mul(remLi, gr));
        rearRr = v4_add(rearRr, v4_mul(remRr, gr)); rearRi = v4_add(rearRi, v4_mul(remRi, gr));
        subLr = v4_add(subLr, v4_mul(remLr, wg)); subLi = v4_add(subLi, v4_mul(remLi, wg));
        subRr = v4_add(subRr, v4_mul(remRr, wg)); subRi = v4_add(subRi, v4_mul(remRi, wg));
    }
    /* INTENSE keeps the front's width: where a bin gives up more of its Side (L - R) than of its Mid
     * (the unmix and the wide pairs take the difference of the channels and leave their sum), the Side
     * taken is bounded at 1 - front_side_keep, and the rear's transferred Side comes down with it on the
     * constant-power circle.  The bound is never under the Mid's own fraction: a part that leaves whole
     * (a hard-panned place gives up Mid and Side alike) is not touched.  Bounding the Side alone left
     * such a part in the front as an anti-phase pair: a left-only instrument reappeared inverted in R. */
    if (s->front_side_keep > 0.0f) {
        const scene_v4 inSr  = v4_mul(half, v4_sub(Lr, Rr)),       inSi  = v4_mul(half, v4_sub(Li, Ri));
        const scene_v4 inMr  = v4_mul(half, v4_add(Lr, Rr)),       inMi  = v4_mul(half, v4_add(Li, Ri));
        const scene_v4 subMr = v4_mul(half, v4_add(subLr, subRr)), subMi = v4_mul(half, v4_add(subLi, subRi));
        const scene_v4 subSr = v4_mul(half, v4_sub(subLr, subRr)), subSi = v4_mul(half, v4_sub(subLi, subRi));
        const scene_v4 e_inS = v4_add(v4_add(v4_mul(inSr, inSr), v4_mul(inSi, inSi)), v4_s(1e-18f));
        const scene_v4 e_inM = v4_add(v4_add(v4_mul(inMr, inMr), v4_mul(inMi, inMi)), v4_s(1e-18f));
        const scene_v4 frac  = v4_div(v4_add(v4_mul(subSr, inSr), v4_mul(subSi, inSi)), e_inS);
        const scene_v4 fracM = v4_clip01(v4_div(v4_add(v4_mul(subMr, inMr), v4_mul(subMi, inMi)), e_inM));
        const scene_v4 keep_a = v4_s(1.0f - s->front_side_keep);
        const scene_v4 max_a = v4_sel(v4_gt(fracM, keep_a), fracM, keep_a);
        const scene_m4 over  = v4_gt(frac, max_a);
        const scene_v4 s_scl = v4_sel(over, v4_div(max_a, v4_add(v4_max0(frac), v4_s(1e-6f))), one);
        const scene_v4 r_rat = v4_sel(over, v4_min(one, v4_div(v4_conserving(max_a),
                                      v4_add(v4_conserving(v4_clip01(frac)), v4_s(1e-6f)))), one);
        const scene_v4 trLr  = v4_sub(rearLr, ambAirLr), trLi = v4_sub(rearLi, ambAirLi);
        const scene_v4 trRr  = v4_sub(rearRr, ambAirRr), trRi = v4_sub(rearRi, ambAirRi);
        const scene_v4 trMr  = v4_mul(half, v4_add(trLr, trRr)), trMi = v4_mul(half, v4_add(trLi, trRi));
        const scene_v4 trSr  = v4_mul(v4_mul(half, v4_sub(trLr, trRr)), r_rat);
        const scene_v4 trSi  = v4_mul(v4_mul(half, v4_sub(trLi, trRi)), r_rat);
        rearLr = v4_add(ambAirLr, v4_add(trMr, trSr)); rearLi = v4_add(ambAirLi, v4_add(trMi, trSi));
        rearRr = v4_add(ambAirRr, v4_sub(trMr, trSr)); rearRi = v4_add(ambAirRi, v4_sub(trMi, trSi));
        subLr  = v4_add(subMr, v4_mul(subSr, s_scl));  subLi  = v4_add(subMi, v4_mul(subSi, s_scl));
        subRr  = v4_sub(subMr, v4_mul(subSr, s_scl));  subRi  = v4_sub(subMi, v4_mul(subSi, s_scl));
    }
    v4_st2_n((float *)(s->subL + k), subLr, subLi, n);
    v4_st2_n((float *)(s->subR + k), subRr, subRi, n);
    if (s->height_gain > 0.0f) {
        const scene_v4 pl4 = v4_ld_n(s->PL + k, n), pr4 = v4_ld_n(s->PR + k, n);
        const scene_v4 fpl4 = v4_ld_n(s->fPL + k, n), fpr4 = v4_ld_n(s->fPR + k, n);
        const scene_v4 inv_p = v4_div(one, v4_add(v4_add(pl4, pr4), v4_s(1e-12f)));
        const scene_v4 q4 = v4_s(s->ht_warm_q);
        const scene_v4 taper_amt = v4_add(v4_s(0.04f), v4_mul(v4_s(0.11f), q4));
        scene_v4 cr4, ci4, psi, dp4, h_prot_amb, h_prot_air, onset_supp, diff_w, anti_w, h_gate_amb, h_gate_air;
        scene_v4 ev4, warm_u, side_r, side_i, srcLr, srcLi, srcRr, srcRi;
        scene_v4 phHLr, phHLi, phHRr, phHRi, ht_b, ht_air_v, h_scl, hr1, hi1, hr2, hi2;
        v4_ld2_n((const float *)(s->C + k), n, &cr4, &ci4);
        psi = v4_mul(v4_mul(v4_s(2.0f), cr4), inv_p);
        dp4 = fc->prot_on ? v4_ld_n(s->d_prot + k, n) : zero;
        if (s->mask_conf < 1.0f) dp4 = v4_mul(dp4, v4_s(s->mask_conf));
        /* Gentle semantic protection (0.35) on orthogonal ambience & wide side, strong protection (0.90)
         * on raw L/R upper air. Explicit centred-vocal gate reads current-hop e_voc whenever vocal
         * semantics are available, independent of centre_on. */
        h_prot_amb = v4_sub(one, v4_mul(v4_s(0.35f), dp4));
        h_prot_air = v4_sub(one, v4_mul(v4_s(0.90f), dp4));
        ev4 = s->have_voc
            ? v4_ld_n((s->height_use_trunk_voc ? s->e_voc_gate : s->e_voc) + k, n)
            : zero;
        if (s->have_voc && s->mask_conf < 1.0f) ev4 = v4_mul(ev4, v4_s(s->mask_conf));
        if (s->have_voc) {
            const scene_v4 voc_c = v4_mul(ev4, commit_smoothstep(psi, 0.50f, 2.5f));
            const scene_v4 voc_keep = v4_sub(one, v4_mul(v4_s(0.85f), voc_c));
            h_prot_amb = v4_mul(h_prot_amb, voc_keep);
            h_prot_air = v4_mul(h_prot_air, voc_keep);
        }
        /* Per-bin transient suppression against 43 ms power (recovers fast enough for reverb tails
         * right after a drum hit while suppressing dry attacks in TFL/TFR). */
        onset_supp = v4_min(one, v4_sqrt(v4_div(v4_add(v4_add(pl4, pr4), v4_s(1e-12f)),
                                                v4_add(v4_add(fpl4, fpr4), v4_s(1e-12f)))));
        diff_w = v4_sub(one, W);
        /* Guarded warm diffuse sustain canopy (500-2500 Hz): active only on diffuse, non-transient,
         * non-vocal bins when overall side energy is sparse (q > 0) and mask rows are fresh. */
        if (s->have_voc && s->mask_conf > 0.0f) {
            const scene_v4 voc_u = v4_sub(one, commit_smoothstep(ev4, 0.45f, 2.5f));
            warm_u = v4_mul(v4_mul(v4_ld_n(s->ht_warm_lo + k, n), commit_smoothstep(diff_w, 0.02f, 5.0f)),
                            v4_mul(v4_mul(onset_supp, onset_supp), v4_mul(voc_u, v4_s(s->mask_conf))));
        } else {
            warm_u = zero;
        }
        /* Wide / antiphase spatial shimmer gate with extra onset_supp factor (effective o^2 after h_gate_amb)
         * to keep delayed antiphase direct impulses restrained while preserving sustained shimmer. */
        anti_w = v4_mul(commit_smoothstep(v4_neg(psi), -0.25f, 1.6666667f), onset_supp);
        h_gate_amb = v4_mul(v4_mul(h_prot_amb, onset_supp), v4_add(one, v4_mul(v4_mul(v4_s(0.85f), q4), warm_u)));
        h_gate_air = v4_mul(h_prot_air, onset_supp);
        side_r = v4_mul(v4_mul(half, v4_sub(Lr, Rr)), v4_mul(v4_s(0.75f), anti_w));
        side_i = v4_mul(v4_mul(half, v4_sub(Li, Ri)), v4_mul(v4_s(0.75f), anti_w));
        ht_b = v4_mul(v4_ld_n(s->ht_hp_base + k, n),
                      v4_sub(one, v4_mul(taper_amt, v4_ld_n(s->ht_hf_taper + k, n))));
        ht_air_v = v4_mul(v4_ld_n(s->ht_air + k, n),
                          v4_mul(v4_add(v4_s(0.20f), v4_mul(v4_s(0.80f), diff_w)), h_gate_air));
        srcLr = v4_add(v4_mul(v4_add(ambLr, side_r), h_gate_amb), v4_mul(Lr, ht_air_v));
        srcLi = v4_add(v4_mul(v4_add(ambLi, side_i), h_gate_amb), v4_mul(Li, ht_air_v));
        srcRr = v4_add(v4_mul(v4_sub(ambRr, side_r), h_gate_amb), v4_mul(Rr, ht_air_v));
        srcRi = v4_add(v4_mul(v4_sub(ambRi, side_i), h_gate_amb), v4_mul(Ri, ht_air_v));
        v4_ld2_n((const float *)(s->phHL + k), n, &phHLr, &phHLi);
        v4_ld2_n((const float *)(s->phHR + k), n, &phHRr, &phHRi);
        /* Height follows startup ramp (fc->m_raw), decoupled from bed rear-trim tx_scale,
         * and applies the complex-coherence delayed-double guard (ht_copy_keep). */
        h_scl = v4_mul(v4_s(s->height_gain * fc->m_raw * s->ht_copy_keep), ht_b);
        v4_cmul(srcLr, srcLi, phHLr, phHLi, &hr1, &hi1);
        v4_cmul(srcRr, srcRi, phHRr, phHRi, &hr2, &hi2);
        v4_st2_n((float *)(s->htL + k), v4_mul(hr1, h_scl), v4_mul(hi1, h_scl), n);
        v4_st2_n((float *)(s->htR + k), v4_mul(hr2, h_scl), v4_mul(hi2, h_scl), n);
    }
    v4_st2_n((float *)(s->rearL + k), rearLr, rearLi, n);
    v4_st2_n((float *)(s->rearR + k), rearRr, rearRi, n);
}

/* Front anchor: a sparse mix of only off-centre and wide parts (no vocal, bass or drums the mask
 * protects) would otherwise move most of the song to the rear and leave the front thin.  The front
 * is X - a S, S = this frame's subtraction at full transfer (sub / cold gain), a = the anchor gain.
 * Its 1 s energy Ex - 2a Rxs + a^2 Es must stay >= keep Ex (keep = 10^(-front_keep_db/10)): the
 * largest such a is the smaller root of the quadratic.  No feedback through the measurement, so it
 * cannot hunt; the gain follows that bound down in 0.3 s and comes back in 2 s.  It scales every
 * transfer and the ambient layer together (cold_bin), so the scene keeps its shape, only quieter.
 * One gain per band (SCENE_ANCHOR_BANDS): with a single one a place moved forward or back whenever
 * any other part of the mix came in (a panned 300-1200 Hz source lost 7 dB of rear when a second one
 * entered at 1.5-5 kHz, and gained 5 dB when a centred one did). */
static void front_anchor(struct scene_state *s, const scene_cpx *XL, const scene_cpx *XR)
{
    const float keep = expf(-s->cfg.front_keep_db * (2.302585092994046f / 10.0f));   /* 10 ** (-db / 10) */
    float ex[SCENE_ANCHOR_BANDS] = { 0 }, rxs[SCENE_ANCHOR_BANDS] = { 0 }, es[SCENE_ANCHOR_BANDS] = { 0 };
    float floor;
    int k, b;

    for (k = 0; k < s->F; k++) {
        const float inv = 1.0f / (s->cold_bin[k] > 1e-3f ? s->cold_bin[k] : 1e-3f);
        float slr, sli, srr, sri;
        if (s->freqs[k] < s->cfg.hp_hz || s->freqs[k] > 6000.0f) continue;
        b = s->anc_band[k];
        slr = s->subL[k].re * inv; sli = s->subL[k].im * inv;
        srr = s->subR[k].re * inv; sri = s->subR[k].im * inv;
        ex[b]  += XL[k].re * XL[k].re + XL[k].im * XL[k].im + XR[k].re * XR[k].re + XR[k].im * XR[k].im;
        rxs[b] += XL[k].re * slr + XL[k].im * sli + XR[k].re * srr + XR[k].im * sri;
        es[b]  += slr * slr + sli * sli + srr * srr + sri * sri;
    }
    for (b = 0; b < SCENE_ANCHOR_BANDS; b++) {
        s->anc_ex[b]  += s->a_anc_meas * (ex[b] - s->anc_ex[b]);
        s->anc_rxs[b] += s->a_anc_meas * (rxs[b] - s->anc_rxs[b]);
        s->anc_es[b]  += s->a_anc_meas * (es[b] - s->anc_es[b]);
    }
    floor = 1e-4f * (s->anc_ex[0] + s->anc_ex[1] + s->anc_ex[2]);
    for (b = 0; b < SCENE_ANCHOR_BANDS; b++) {
        float a_max, disc, target;
        /* a^2 Es - 2a Rxs + (1 - keep) Ex <= 0 */
        disc = s->anc_rxs[b] * s->anc_rxs[b] - s->anc_es[b] * (1.0f - keep) * s->anc_ex[b];
        /* a band 40 dB under the others holds only leakage: nothing to protect, and its gain must
         * not be found closed when its own part comes in */
        if (s->anc_es[b] <= 1e-12f || disc < 0.0f || s->anc_ex[b] < floor) a_max = 1.0f;   /* never takes that much at any a */
        else a_max = (s->anc_rxs[b] - sqrtf(disc)) / s->anc_es[b];
        target = a_max < 0.0f ? 0.0f : (a_max > 1.0f ? 1.0f : a_max);
        s->anchor[b] += (target < s->anchor[b] ? s->a_anc_att : s->a_anc_rel) * (target - s->anchor[b]);
    }
}

/* Centre: the part of the front that is lead vocal (net output 0, 30 ms attack / 300 ms release)
 * AND centred (43 ms similarity 2 Re(L R*) / (|L|^2 + |R|^2) near 1) AND above ~200 Hz moves from L/R to C:
 * L, R lose w M each (M = the front mid), C gets sqrt(2 w (2 - w)) M, so the power of a centred source is
 * kept. Runs after the front anchor: the anchor measures the rear transfers only. The amp's own centre
 * (derived from L + R) gets correspondingly less of the vocal.
 * ponytail: per-bin scalar loop plus one inverse FFT per hop; NEON lanes if the realtime budget gets tight. */
/* The centre takes the voice up to here and leaves the top in L/R.  The net calls every centred sibilant,
 * hat and cymbal "voice", so without a ceiling the centre held most of a song's 6-16 kHz (on one song the
 * front L/R kept -8.1 dB of it and C -1.3 dB), and the centre's tweeter path is far weaker than the front
 * doors' and A-pillars': the top was heard cut. */
#ifndef SCENE_CENTRE_TOP_LO
#define SCENE_CENTRE_TOP_LO 4000.0f
#define SCENE_CENTRE_TOP_HI 6000.0f
#endif
/* The section gate (GUITAR round): per frame, the same power-weighted band sums that make voc_band
 * also make the voc-minus-other contrast and the ownership sum; both EMAs run at 1 s and are seeded
 * from the first control (a rock opener must not start with 3 s of un-gated move).  The latch is
 * integer counters, no per-bin cost; the amount slews so a section change is a fade.  When the gate
 * is shut w = 0 and the centre bus sees the phantom voice (0.808 M), never the partial move that the
 * centre trim (stereo_upmix.c) identified as bus 2's worst case: the gate's steady states are full
 * and off, like the trim's. */
static void centre_vocal(struct scene_state *s, const scene_cpx *XL, const scene_cpx *XR)
{
    float voc_num = 0.0f, voc_den = 0.0f, oth_num = 0.0f, own_num = 0.0f, confirm_num = 0.0f;
    const float conf = s->mask_conf;
    const float *tx_row = s->have_voc_split ? s->voc_split_row : s->voc_row;
    const int probe_ready = s->have_voc_split && s->centre_clean_matrix &&
                            s->probe_hops_left > 0 && conf >= 1.0f;
    const int split_c_mode = s->have_voc_split && s->centre_clean_matrix;
    const float split_band_gate = split_c_mode ? scene_smoothstep(s->e_split_band, 0.008f, 0.030f) : 1.0f;
    int k;

    if (s->probe_hops_left > 0) s->probe_hops_left--;
    for (k = 0; k < s->F; k++) {
        float v = tx_row[s->mbin[k]], ev = s->e_voc[k], psi, w, g, mr, mi;
        const float gate_eff = s->gate_g;
        v = v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f;
        if (split_c_mode) {
            const float evc = s->e_voc_c[k];
            ev = evc * scene_smoothstep(evc, 0.018f, 0.075f) * split_band_gate;
        }
        /* e_voc and e_voc_gate were already updated once before output_quad() so height synthesis
         * sees the current hop without 5.33 ms lag and independent of centre_on. */
        if (s->freqs[k] >= 220.0f && s->freqs[k] <= 6000.0f) {
            const float p = s->PL[k] + s->PR[k];
            voc_num += s->e_voc_gate[k] * p;
            voc_den += p;
            confirm_num += v * p;
            oth_num += s->oth_row[s->mbin[k]] * p;
            own_num += s->own_row[s->mbin[k]] * p;
        }
        psi = 2.0f * s->C[k].re / (s->PL[k] + s->PR[k] + 1e-12f);
        const float low_taper = scene_smoothstep(s->freqs[k], 150.0f, 250.0f);
        const float high_taper = (1.0f - scene_smoothstep(s->freqs[k], SCENE_CENTRE_TOP_LO, SCENE_CENTRE_TOP_HI));
        w = s->centre_frac * ev * scene_smoothstep(psi, 0.6f, 0.9f) * low_taper * high_taper;
        /* the centre trim (stereo_upmix.c) and the section gate: gate_eff stays 1.0 while open */
        w *= s->centre_scale * gate_eff * conf;
        const float mid_fast=s->fPL[k]+s->fPR[k]+2.0f*s->fC[k].re;
        const float mid_slow=s->dPL[k]+s->dPR[k]+2.0f*s->dC[k].re;
        const float rise=(mid_fast>mid_slow && mid_fast>1e-12f)
            ? 1.0f-(mid_slow>0.0f?mid_slow:0.0f)/mid_fast : 0.0f;
        const float grab_weight=(v>ev?v:ev)*rise;

        {
            const float preserve = grab_weight * (1.0f - gate_eff) * conf * low_taper * high_taper;
            const float mid_re = preserve*0.5f*(s->subL[k].re+s->subR[k].re);
            const float mid_im = preserve*0.5f*(s->subL[k].im+s->subR[k].im);
            s->subL[k].re-=mid_re; s->subR[k].re-=mid_re;
            s->subL[k].im-=mid_im; s->subR[k].im-=mid_im;
        }
        mr = 0.5f * ((XL[k].re - s->subL[k].re) + (XR[k].re - s->subR[k].re));
        mi = 0.5f * ((XL[k].im - s->subL[k].im) + (XR[k].im - s->subR[k].im));
        if (s->centre_clean_matrix) {
            /* Clean diagonal matrix (clear_512): Bus_L = -2 dB * L, Bus_C = -3 dB * C, zero crosstalk.
             * Constant-power split capped at 65% to C (35% stays in front doors for chest warmth):
             * 2*(0.7943*sqrt(1-w))^2 + (0.7079*sqrt(2*w)*1.12201845)^2 == 2*0.7943^2 (+0.000 dB flat). */
            const float w_eff = w * 0.65f;
            const float sub_frac = 1.0f - sqrtf(1.0f - w_eff);
            g = sqrtf(2.0f * w_eff) * 1.122018454f;
            s->subL[k].re += sub_frac * mr; s->subL[k].im += sub_frac * mi;
            s->subR[k].re += sub_frac * mr; s->subR[k].im += sub_frac * mi;
            s->ctrX[k].re = g * mr;         s->ctrX[k].im = g * mi;
        } else {
            const float front_bound = 1.5848931925f * w;
            const float centre_bound = 1.4142135624f - 1.1246826504f * (1.0f - w);
            g = front_bound < centre_bound ? front_bound : centre_bound;
            s->subL[k].re += w * mr; s->subL[k].im += w * mi;
            s->subR[k].re += w * mr; s->subR[k].im += w * mi;
            s->ctrX[k].re = g * mr;  s->ctrX[k].im = g * mi;
        }
    }
    s->voc_band = voc_den > 1e-12f ? voc_num / voc_den : 0.0f;
    /* Strict closed-only 57-hop (304 ms) dwell: accumulate only while the gate is closed and enabled,
     * never carrying pre-closure dwell across a closing edge. */
    if (s->gate_on && s->have_voc && conf >= 0.5f &&
        (!s->centre_clean_matrix || voc_den > 1e-12f)) {
        const float den = voc_den > 1e-12f ? voc_den : 1.0f;
        const float dif = (voc_num - oth_num) / den, sum = own_num / den;
        const float step = (float)s->gate_state - s->gate_g;

        if (!s->gate_seeded) {
            s->e_dif = dif; s->e_sum = sum; s->gate_seeded = 1;
        } else {
            s->e_dif += s->a_gate * (dif - s->e_dif);
            s->e_sum += s->a_gate * (sum - s->e_sum);
        }
        if (s->gate_state) {
            s->probe_hold = 0;
            if (s->e_dif < SCENE_GATE_SHUT_DIF && s->e_sum > SCENE_GATE_SHUT_SUM) {
                if (++s->gate_cnt >= s->gate_enter) { s->gate_state = 0; s->gate_cnt = 0; s->probe_hold = 0; }
            } else s->gate_cnt = 0;
        } else {
            if (probe_ready && voc_den > 1e-12f && confirm_num >= 0.5f * voc_den) {
                if (s->probe_hold < 57) s->probe_hold++;
            } else {
                s->probe_hold = 0;
            }
            if (s->e_dif > SCENE_GATE_LEAVE_DIF) {
                if (++s->gate_cnt >= s->gate_leave) {
                    s->gate_state = 1; s->gate_cnt = 0; s->probe_hold = 0; s->gate_open_slow++;
                } else if (s->early_gate_on && s->have_voc_split && s->centre_clean_matrix &&
                           s->probe_hold >= 57 &&
                           s->e_dif > -SCENE_GATE_SHUT_DIF &&
                           s->e_sum < SCENE_GATE_SHUT_SUM) {
                    s->gate_state = 1; s->gate_cnt = 0; s->probe_hold = 0; s->gate_open_fast++;
                }
            } else s->gate_cnt = 0;
        }
        s->gate_g += step > s->gate_slew ? s->gate_slew : (step < -s->gate_slew ? -s->gate_slew : step);
    } else {
        s->probe_hold = 0;
    }
}

/* Bleed cancellation (s->blen == 0) opposes J525 Bank 1's -3 dB L/R -> surround feed.  It must
 * see XL - subL AFTER centre_vocal moves the lead vocal to C (which has zero J525 surround gain),
 * otherwise pre-centre L/R vocal energy over-cancels into anti-phase vocal on busLs/bus6. */
static inline void bleed_cancel_quad(struct scene_state *s, const scene_cpx *XL, const scene_cpx *XR, int k, int n)
{
    const scene_v4 bc = v4_mul(v4_s(s->cfg.bleed_cancel), v4_ld_n(s->hp + k, n));
    scene_v4 Lr, Li, Rr, Ri, subLr, subLi, subRr, subRi, rearLr, rearLi, rearRr, rearRi;

    v4_ld2_n((const float *)(XL + k), n, &Lr, &Li);
    v4_ld2_n((const float *)(XR + k), n, &Rr, &Ri);
    v4_ld2_n((const float *)(s->subL + k), n, &subLr, &subLi);
    v4_ld2_n((const float *)(s->subR + k), n, &subRr, &subRi);
    v4_ld2_n((const float *)(s->rearL + k), n, &rearLr, &rearLi);
    v4_ld2_n((const float *)(s->rearR + k), n, &rearRr, &rearRi);
    rearLr = v4_sub(rearLr, v4_mul(v4_sub(Lr, subLr), bc));
    rearLi = v4_sub(rearLi, v4_mul(v4_sub(Li, subLi), bc));
    rearRr = v4_sub(rearRr, v4_mul(v4_sub(Rr, subRr), bc));
    rearRi = v4_sub(rearRi, v4_mul(v4_sub(Ri, subRi), bc));
    v4_st2_n((float *)(s->rearL + k), rearLr, rearLi, n);
    v4_st2_n((float *)(s->rearR + k), rearRr, rearRi, n);
}

void scene_engine_frame(struct scene_state *s, const scene_cpx *XL, const scene_cpx *XR, int t)
{
    const struct scene_config *cfg = &s->cfg;
    const int F = s->F, G = s->G;
    const int use_clusters = cfg->cluster != 0;
    struct frame_ctx fc;
    struct frame_scratch sc;
    float gPL[SCENE_GROUPS_MAX], gPR[SCENE_GROUPS_MAX], gdPL[SCENE_GROUPS_MAX], gdPR[SCENE_GROUPS_MAX];
    float gPN[SCENE_GROUPS_MAX], gPS[SCENE_GROUPS_MAX], p[SCENE_GROUPS_MAX], e_g[SCENE_GROUPS_MAX], wide[SCENE_GROUPS_MAX];
    scene_cpx gC[SCENE_GROUPS_MAX], gdC[SCENE_GROUPS_MAX];
    scene_v4 bmax;
    float blockmax, eps_abs, m;
    int k, g;

    fc.unmix = cfg->unmix && use_clusters;
    fc.inst_on = s->have_mask;
    fc.prot_on = s->have_mask && cfg->duck_from_mask;
    fc.gamma_on = cfg->inst_gamma != 1.0f || cfg->inst_gamma_lo > 0.0f;   /* some gamma_vec[k] != 1 */
    m = t + 1 >= SCENE_RAMP_HOPS ? 1.0f : (float)(t + 1) / (float)SCENE_RAMP_HOPS;   /* min(1, (t+1)/ramp_hops) */
    fc.m_raw = m;
    fc.m = m * s->tx_scale;                                     /* the ambient layer comes down with the transfers */
    for (k = 0; k < F; k++)                                     /* times the band's anchor: 1 unless it holds the transfers back */
        s->cold_bin[k] = m * s->anchor[s->anc_band[k]] * s->tx_scale;
    sc.PN = (float *)(((uintptr_t)s->fft_scratch + 15u) & ~(uintptr_t)15u);
    sc.PS = sc.PN + SCENE_BINS4;
    sc.w_member = sc.PS + SCENE_BINS4;
    sc.q_b = sc.w_member + SCENE_BINS4;
    sc.a_scale = sc.q_b + SCENE_BINS4;
    sc.pc_eff = sc.a_scale + SCENE_BINS4;

    s->t = t;
    if (s->pending_reset) {                                     /* track change (Now Playing): song-level state only */
        if (use_clusters) scene_clusters_reset(&s->clusters);
        memset(s->e_long, 0, sizeof s->e_long);
        /* the gate read the last song's sections: the next one starts with its move un-gated
         * (like the centre trim in stereo_upmix.c, which the track change also ends) */
        s->gate_g = 1.0f; s->gate_state = 1; s->gate_cnt = 0; s->e_dif = 0.0f; s->e_sum = 0.0f;
        s->gate_seeded = 0;
        s->probe_hold = 0;
        s->probe_hops_left = 0;
        s->ht_warm_power = 0.0f; s->ht_warm_q = 0.0f; s->ht_copy_keep = 1.0f;
        s->pending_reset = 0;
    }

    /* statistics; blockmax = max(max(fPL + fPR), 1e-12) */
    bmax = v4_s(1e-12f);
    for (k = 0; k + 4 <= F; k += 4) stats_quad(s, XL, XR, k, 4, t == 0, &bmax);
    if (k < F) stats_quad(s, XL, XR, k, F - k, t == 0, &bmax);
    blockmax = v4_hmax(bmax);
    fc.eps_bin = 1e-4f * blockmax;

    for (k = 0; k + 4 <= F; k += 4) slowpan_quad(s, &sc, k, 4, fc.eps_bin);
    if (k < F) slowpan_quad(s, &sc, k, F - k, fc.eps_bin);

    /* pooled statistics per group (bincount order = bin order): the slow pan, the histogram, the membership.
     * A group is a contiguous run of bins (scene_erb_groups), so the eight sums run bin by bin per group
     * with the accumulators in registers: the same additions in the same order as the scatter form. */
    for (g = 0, k = 0; g < G; ) {
        if (g + 4 <= G && s->group_count[g] == 4 && s->group_count[g + 1] == 4 &&
            s->group_count[g + 2] == 4 && s->group_count[g + 3] == 4) {
            /* four groups of four bins (every group above 2 kHz): one 4x4 transpose per array puts the
             * j-th bin of each group in row j, then ((row0 + row1) + row2) + row3 is the scalar order */
            scene_v4 a0, a1, a2, a3, b0, b1, b2, b3;
            v4_ld2((const float *)(s->C + k), &a0, &b0); v4_ld2((const float *)(s->C + k + 4), &a1, &b1);
            v4_ld2((const float *)(s->C + k + 8), &a2, &b2); v4_ld2((const float *)(s->C + k + 12), &a3, &b3);
            v4_transpose(&a0, &a1, &a2, &a3); v4_transpose(&b0, &b1, &b2, &b3);
            v4_st2((float *)(gC + g), v4_add(v4_add(v4_add(a0, a1), a2), a3), v4_add(v4_add(v4_add(b0, b1), b2), b3));
            v4_ld2((const float *)(s->dC + k), &a0, &b0); v4_ld2((const float *)(s->dC + k + 4), &a1, &b1);
            v4_ld2((const float *)(s->dC + k + 8), &a2, &b2); v4_ld2((const float *)(s->dC + k + 12), &a3, &b3);
            v4_transpose(&a0, &a1, &a2, &a3); v4_transpose(&b0, &b1, &b2, &b3);
            v4_st2((float *)(gdC + g), v4_add(v4_add(v4_add(a0, a1), a2), a3), v4_add(v4_add(v4_add(b0, b1), b2), b3));
            a0 = v4_ld(s->PL + k); a1 = v4_ld(s->PL + k + 4); a2 = v4_ld(s->PL + k + 8); a3 = v4_ld(s->PL + k + 12);
            b0 = v4_ld(s->PR + k); b1 = v4_ld(s->PR + k + 4); b2 = v4_ld(s->PR + k + 8); b3 = v4_ld(s->PR + k + 12);
            v4_transpose(&a0, &a1, &a2, &a3); v4_transpose(&b0, &b1, &b2, &b3);
            v4_st(gPL + g, v4_add(v4_add(v4_add(a0, a1), a2), a3)); v4_st(gPR + g, v4_add(v4_add(v4_add(b0, b1), b2), b3));
            a0 = v4_ld(s->dPL + k); a1 = v4_ld(s->dPL + k + 4); a2 = v4_ld(s->dPL + k + 8); a3 = v4_ld(s->dPL + k + 12);
            b0 = v4_ld(s->dPR + k); b1 = v4_ld(s->dPR + k + 4); b2 = v4_ld(s->dPR + k + 8); b3 = v4_ld(s->dPR + k + 12);
            v4_transpose(&a0, &a1, &a2, &a3); v4_transpose(&b0, &b1, &b2, &b3);
            v4_st(gdPL + g, v4_add(v4_add(v4_add(a0, a1), a2), a3)); v4_st(gdPR + g, v4_add(v4_add(v4_add(b0, b1), b2), b3));
            g += 4; k += 16;
        } else {                                                /* the narrow low groups (2 and 3 bins) */
            const int end = k + s->group_count[g];
            float pl = 0.0f, pr = 0.0f, cre = 0.0f, cim = 0.0f, dpl = 0.0f, dpr = 0.0f, dcr = 0.0f, dci = 0.0f;
            for (; k < end; k++) {
                pl += s->PL[k]; pr += s->PR[k]; cre += s->C[k].re; cim += s->C[k].im;
                dpl += s->dPL[k]; dpr += s->dPR[k]; dcr += s->dC[k].re; dci += s->dC[k].im;
            }
            gPL[g] = pl; gPR[g] = pr; gC[g].re = cre; gC[g].im = cim;
            gdPL[g] = dpl; gdPR[g] = dpr; gdC[g].re = dcr; gdC[g].im = dci;
            g++;
        }
    }
    scene_decompose_frame(gPL, gPR, gC, G, gPN, gPS, NULL, NULL, NULL, NULL, NULL);
    m = 1e-12f;
    for (g = 0; g < G; g++) if (gPL[g] + gPR[g] > m) m = gPL[g] + gPR[g];
    eps_abs = 1e-4f * m;
    scene_centre_removed_pan(gPL, gPR, gC, G, eps_abs, gPN, p, e_g, NULL);
    for (g = 0; g < G; g++) {
        float wg = e_g[g] < 2.0f * s->ps_den[g] + eps_abs ? e_g[g] : 2.0f * s->ps_den[g] + eps_abs;
        s->ps_num[g] += s->a_slow * (wg * p[g] - s->ps_num[g]);
        s->ps_den[g] += s->a_slow * (wg - s->ps_den[g]);
        s->p_slow[g] = s->ps_num[g] / (s->ps_den[g] + 1e-12f);
    }
    /* (the Python's per-group w_fast and the per-bin fPN are computed and never used: not ported) */

    if (use_clusters) {
        /* eligibility: a valid centre-removed place pan on the long statistics (double-tracks and
         * ambience are invalid: their L/R difference is not a panned source), no anti-phase */
        float dPN[SCENE_GROUPS_MAX], dp[SCENE_GROUPS_MAX], de[SCENE_GROUPS_MAX];
        int dv[SCENE_GROUPS_MAX], ok[SCENE_GROUPS_MAX];
        scene_decompose_frame(gdPL, gdPR, gdC, G, dPN, NULL, NULL, NULL, NULL, NULL, NULL);
        scene_centre_removed_pan(gdPL, gdPR, gdC, G, eps_abs, dPN, dp, de, dv);
        for (g = 0; g < G; g++)
            /* a cross term below eps_abs has no angle to test (one channel silent): not anti-phase */
            ok[g] = dv[g] && de[g] > 1e-3f * blockmax
                    && (gdC[g].re * gdC[g].re + gdC[g].im * gdC[g].im <= eps_abs * eps_abs
                        || angle_within(gdC[g].re, gdC[g].im, s->cos_theta_max))
                    && g > 0 && s->group_freq[g] >= cfg->hp_hz && s->group_freq[g] <= 6000.0f;
        scene_clusters_update_profile(&s->clusters, p, e_g, ok, G,
                                      s->match_return_sound ? s->group_octave : NULL);
        /* membership per BIN from the bin's own slow pan: a bin shared by a panned source and a
         * centred one sits between the place and the centre and gets ~no membership (stays front) */
        scene_clusters_membership(&s->clusters, s->p_slow_bin, s->pb_den, F, sc.w_member, sc.q_b, sc.a_scale);
        for (k = 0; k + 4 <= F; k += 4) holds_quad(s, &sc, k, 4);
        if (k < F) holds_quad(s, &sc, k, F - k);
    } else {
        for (k = 0; k + 4 <= F; k += 4) nocluster_quad(s, &sc, k, 4);
        if (k < F) nocluster_quad(s, &sc, k, F - k);
    }

    /* wide uncorrelated pairs (13.2 item 10): envelope-correlated, incoherent, near-centre */
    if (cfg->wide_pair) {
        float eL[SCENE_GROUPS_MAX], eR[SCENE_GROUPS_MAX];
        for (g = 0; g < G; g++) eL[g] = eR[g] = 0.0f;
        for (k = 0; k < F; k++) {
            eL[s->group[k]] += XL[k].re * XL[k].re + XL[k].im * XL[k].im;
            eR[s->group[k]] += XR[k].re * XR[k].re + XR[k].im * XR[k].im;
        }
        for (g = 0; g < G; g++) {
            float vL, vR, corr, coh;
            s->envL[g] += s->a_env * (eL[g] - s->envL[g]); s->envR[g] += s->a_env * (eR[g] - s->envR[g]);
            s->envLR[g] += s->a_env * (eL[g] * eR[g] - s->envLR[g]);
            s->envLL[g] += s->a_env * (eL[g] * eL[g] - s->envLL[g]);
            s->envRR[g] += s->a_env * (eR[g] * eR[g] - s->envRR[g]);
            vL = s->envLL[g] - s->envL[g] * s->envL[g]; if (vL < 0.0f) vL = 0.0f;
            vR = s->envRR[g] - s->envR[g] * s->envR[g]; if (vR < 0.0f) vR = 0.0f;
            corr = (s->envLR[g] - s->envL[g] * s->envR[g]) / (sqrtf(vL * vR) + 1e-12f);
            coh = gPS[g] / (gPS[g] + gPN[g] + 1e-12f);
            wide[g] = scene_smoothstep(corr, 0.5f, 0.8f) * (1.0f - scene_smoothstep(coh, 0.35f, 0.6f))
                      * (1.0f - scene_smoothstep(fabsf(s->p_slow[g]), 0.2f, 0.4f));
        }
    }

    /* Update vocal posteriors once per frame before output_quad() so clear_512 height synthesis
     * reads the current hop regardless of centre_on (zero 5.33 ms lag). Height keeps e_voc (30/300 ms);
     * clear_512 split centre_vocal uses a dedicated C-only asymmetric smoother (e_voc_c + e_split_band). */
    s->centre_on = s->have_voc && s->centre_frac > 0.0f;
    if (s->have_voc && s->mask_conf > 0.0f) {
        const float *tx_row = s->have_voc_split ? s->voc_split_row : s->voc_row;
        const int split_c_mode = s->have_voc_split && s->centre_clean_matrix;
        float sb_num = 0.0f, sb_den = 0.0f;
        for (k = 0; k < F; k++) {
            const int mb = s->mbin[k];
            float vg = s->voc_row[mb];
            float vt = tx_row[mb];
            float ev = s->e_voc[k], eg = s->e_voc_gate[k];
            vg = vg > 0.0f ? (vg < 1.0f ? vg : 1.0f) : 0.0f;
            vt = vt > 0.0f ? (vt < 1.0f ? vt : 1.0f) : 0.0f;
            ev += (vt > ev ? s->a_vatt : s->a_drel) * (vt - ev);
            eg += (vg > eg ? s->a_datt : s->a_drel) * (vg - eg);
            s->e_voc[k] = ev;
            s->e_voc_gate[k] = eg;
            if (split_c_mode) {
                float evc = s->e_voc_c[k];
                if (vt > evc) {
                    const float p = s->PL[k] + s->PR[k];
                    const float psi = 2.0f * s->C[k].re / (p + 1e-12f);
                    const float mid_fast = s->fPL[k] + s->fPR[k] + 2.0f * s->fC[k].re;
                    const float mid_slow = s->dPL[k] + s->dPR[k] + 2.0f * s->dC[k].re;
                    const float rise = (mid_fast > mid_slow && mid_fast > 1e-12f)
                        ? 1.0f - (mid_slow > 0.0f ? mid_slow : 0.0f) / mid_fast : 0.0f;
                    /* Slow 15 ms attack on weak residuals (<0.08) to reject brief guitar blips,
                     * snapping to 3 ms (0.83) on verified coherent vocal evidence (>=0.20) and
                     * 1-hop (0.95) on rising coherent Mid syllables. */
                    const float pos_v = scene_smoothstep(vt, 0.08f, 0.22f) * scene_smoothstep(psi, 0.50f, 0.80f);
                    const float boost = rise * pos_v;
                    const float a_catt = 0.299150f + (0.830987f - 0.299150f) * pos_v + (0.95f - 0.830987f) * boost;
                    evc += a_catt * (vt - evc);
                } else {
                    /* Dual-rate C release: 35 ms when split evidence collapses, 85 ms during legato vocal sustain */
                    const float sust = scene_smoothstep(vt, 0.05f, 0.20f);
                    const float a_crel = 0.141339f + (0.060817f - 0.141339f) * sust;
                    evc += a_crel * (vt - evc);
                }
                s->e_voc_c[k] = evc;
                if (s->freqs[k] >= 220.0f && s->freqs[k] <= 6000.0f) {
                    const float p = s->PL[k] + s->PR[k];
                    sb_num += vt * p;
                    sb_den += p;
                }
            }
        }
        if (split_c_mode) {
            const float sb = sb_den > 1e-12f ? sb_num / sb_den : 0.0f;
            const float a_sb = sb > s->e_split_band
                ? (0.358820f + (0.88f - 0.358820f) * scene_smoothstep(sb, 0.03f, 0.12f))
                : (0.141339f + (0.060817f - 0.141339f) * scene_smoothstep(sb, 0.05f, 0.15f));
            s->e_split_band += a_sb * (sb - s->e_split_band);
        } else {
            /* Genuinely plain frame (no split row): drop dormant split history so later
             * re-entry cannot inherit stale pre-plain vocal evidence. */
            memset(s->e_voc_c, 0, sizeof s->e_voc_c);
            s->e_split_band = 0.0f;
        }
    } else if (s->have_voc && s->have_voc_split && s->centre_clean_matrix) {
        /* Worker cooldown / zero-confidence gap: decay C-only split history toward 0
         * (35 ms collapse rate) so post-cooldown recovery cannot revive stale pre-gap vocals. */
        for (k = 0; k < F; k++) s->e_voc_c[k] *= (1.0f - 0.141339f);
        s->e_split_band *= (1.0f - 0.141339f);
    }
    if (s->height_gain > 0.0f) {
        const float inv_n2 = 1.0f / ((float)SCENE_NFFT * (float)SCENE_NFFT);
        float p_side = 0.0f, z_mid = 1e-12f, c_abs = 0.0f, c_im = 0.0f;
        for (k = 0; k < F; k++) {
            const float f = s->freqs[k];
            if (f >= 500.0f && f < 9000.0f) {
                const float dr = XL[k].re - XR[k].re;
                const float di = XL[k].im - XR[k].im;
                p_side += (dr * dr + di * di) * inv_n2;
                if (f < 2500.0f) {
                    const float cr = s->C[k].re, ci = s->C[k].im;
                    z_mid += s->PL[k] + s->PR[k];
                    c_abs += sqrtf(cr * cr + ci * ci);
                    c_im  += fabsf(ci);
                }
            }
        }
        {
            const float a_wp = p_side > s->ht_warm_power ? 0.05193606f : 0.01762069f;
            s->ht_warm_power += a_wp * (p_side - s->ht_warm_power);
            s->ht_warm_q = 1.0f - scene_smoothstep(s->ht_warm_power, 0.0015f, 0.0045f);
        }
        {
            const float c_coh = 2.0f * c_abs / z_mid;
            const float j_im  = 2.0f * c_im  / z_mid;
            s->ht_copy_keep = 1.0f - 0.82f * scene_smoothstep(c_coh, 0.92f, 0.985f) *
                                             scene_smoothstep(j_im,  0.18f, 0.42f);
        }
    }

    for (k = 0; k + 4 <= F; k += 4) output_quad(s, &sc, &fc, XL, XR, wide, k, 4);
    if (k < F) output_quad(s, &sc, &fc, XL, XR, wide, k, F - k);
    if (cfg->front_keep_db > 0.0f) front_anchor(s, XL, XR);
    if (s->centre_on) centre_vocal(s, XL, XR);
    else { s->voc_band = 0.0f; s->probe_hold = 0; s->probe_hops_left = 0; }
    if (cfg->bleed_cancel > 0.0f && s->blen == 0) {
        for (k = 0; k + 4 <= F; k += 4) bleed_cancel_quad(s, XL, XR, k, 4);
        if (k < F) bleed_cancel_quad(s, XL, XR, k, F - k);
    }
}

/* ----------------------------------------------------------------------------- block driver (SceneStream) */
/* one sample through a ring delay line: out = line[pos]; line[pos] = in; pos = (pos + 1) % len */
static void delay2(float line[][2], int *pos, int len, float *l, float *r)
{
    float ol = line[*pos][0], orr = line[*pos][1];
    line[*pos][0] = *l; line[*pos][1] = *r;
    *pos = *pos + 1 == len ? 0 : *pos + 1;
    *l = ol; *r = orr;
}

/* frame[0..N) of the ring from pad index base, windowed: out_l/out_r (split L/R for the FFT pair); the
 * ring wraps at most once, so two contiguous runs (NEON on the runs, the same multiply per sample as scalar) */
static void window_frame(const struct scene_state *s, int base, float *out_l, float *out_r)
{
    const int N = SCENE_NFFT, M = SCENE_RING - 1;
    int n = 0;
    while (n < N) {
        const int idx = (base + n) & M;
        int run = SCENE_RING - idx;
        if (run > N - n) run = N - n;
        {
            const float *in = &s->inbuf[idx][0], *w = s->window + n;
            float *ol = out_l + n, *orr = out_r + n;
            int i = 0;
#if SCENE_ENGINE_NEON
            for (; i + 4 <= run; i += 4) {
                const float32x4x2_t lr = vld2q_f32(in + 2 * i);
                const float32x4_t wv = vld1q_f32(w + i);
                vst1q_f32(ol + i, vmulq_f32(lr.val[0], wv));
                vst1q_f32(orr + i, vmulq_f32(lr.val[1], wv));
            }
#endif
            for (; i < run; i++) {
                ol[i] = in[2 * i] * w[i];
                orr[i] = in[2 * i + 1] * w[i];
            }
        }
        n += run;
    }
}

/* overlap-add of the four synthesis signals (subL, subR, rearL, rearR, windowed) into the ring from pad index base */
static void ola_frame(struct scene_state *s, int base, const float *a0, const float *b0, const float *a1, const float *b1)
{
    const int N = SCENE_NFFT, M = SCENE_RING - 1;
    int n = 0;
    while (n < N) {
        const int idx = (base + n) & M;
        int run = SCENE_RING - idx;
        if (run > N - n) run = N - n;
        {
            float *o = &s->ola[idx][0];
            const float *w = s->window + n;
            int i = 0;
#if SCENE_ENGINE_NEON
            for (; i + 4 <= run; i += 4) {
                const float32x4_t wv = vld1q_f32(w + i);
                float32x4x4_t acc = vld4q_f32(o + 4 * i);          /* channel c of four samples in val[c] */
                acc.val[0] = vaddq_f32(acc.val[0], vmulq_f32(vld1q_f32(a0 + n + i), wv));
                acc.val[1] = vaddq_f32(acc.val[1], vmulq_f32(vld1q_f32(b0 + n + i), wv));
                acc.val[2] = vaddq_f32(acc.val[2], vmulq_f32(vld1q_f32(a1 + n + i), wv));
                acc.val[3] = vaddq_f32(acc.val[3], vmulq_f32(vld1q_f32(b1 + n + i), wv));
                vst4q_f32(o + 4 * i, acc);
            }
#endif
            for (; i < run; i++) {
                o[4 * i + 0] += a0[n + i] * w[i];
                o[4 * i + 1] += b0[n + i] * w[i];
                o[4 * i + 2] += a1[n + i] * w[i];
                o[4 * i + 3] += b1[n + i] * w[i];
            }
        }
        n += run;
    }
}

/* The hop's H final samples from pad index base, four per step on each contiguous run of the ring (it
 * wraps at most once): front = in - ola / 2, rear = ola / 2, six channels out, the ring entries zeroed
 * behind. Only for the plain path (no delay line, no bleed cancel: variant J) with room for the whole hop;
 * push_chunk's scalar loop covers the rest. The division by two is exact, so the lane multiply by 0.5 and
 * the scalar tail's / 2.0f are the same bits. */
static void emit_hop(struct scene_state *s, int base, float *out)
{
    const int H = SCENE_HOP, M = SCENE_RING - 1;
    const scene_v4 half = v4_s(0.5f), zero = v4_zero();
    int n = 0;
    while (n < H) {
        const int idx = (base + n) & M;
        int run = SCENE_RING - idx, i = 0;
        if (run > H - n) run = H - n;
        for (; i + 4 <= run; i += 4) {
            float *o = out + 6 * (n + i), *ol = &s->ola[idx + i][0];
            scene_v4 inl, inr, o0, o1, o2, o3;
            v4_ld2(&s->inbuf[idx + i][0], &inl, &inr);
            v4_ld4(ol, &o0, &o1, &o2, &o3);
            v4_st_stride(o, v4_sub(inl, v4_mul(o0, half)), 6);
            v4_st_stride(o + 1, v4_sub(inr, v4_mul(o1, half)), 6);
            v4_st_stride(o + 2, v4_mul(v4_ld(s->ola_c + idx + i), half), 6);
            v4_st(s->ola_c + idx + i, zero);
            v4_st_stride(o + 3, zero, 6);
            v4_st_stride(o + 4, v4_mul(o2, half), 6);
            v4_st_stride(o + 5, v4_mul(o3, half), 6);
            v4_st(ol, zero); v4_st(ol + 4, zero); v4_st(ol + 8, zero); v4_st(ol + 12, zero);
        }
        for (; i < run; i++) {                                      /* the run's odd samples (the ring index is any) */
            float *o = out + 6 * (n + i), *ol = &s->ola[idx + i][0];
            o[0] = s->inbuf[idx + i][0] - ol[0] / 2.0f;
            o[1] = s->inbuf[idx + i][1] - ol[1] / 2.0f;
            o[2] = s->ola_c[idx + i] / 2.0f; o[3] = 0.0f;
            o[4] = ol[2] / 2.0f; o[5] = ol[3] / 2.0f;
            ol[0] = ol[1] = ol[2] = ol[3] = 0.0f;
            s->ola_c[idx + i] = 0.0f;
        }
        n += run;
    }
}

static float delay1(float *line, int *pos, int len, float v)
{
    float o = line[*pos];
    line[*pos] = v;
    *pos = *pos + 1 == len ? 0 : *pos + 1;
    return o;
}

static float allpass1(float *buf, int *pos, int len, float g, float x)
{
    const float d = buf[*pos];
    float w = x + g * d;
    const float y = d - g * w;
    if (w > -1.0e-20f && w < 1.0e-20f) w = 0.0f;
    if (w > 4.0f) w = 4.0f;
    else if (w < -4.0f) w = -4.0f;
    buf[*pos] = w;
    *pos = *pos + 1 == len ? 0 : *pos + 1;
    return y;
}

static void ola_height_frame(struct scene_state *s, int base, const float *hl, const float *hr)
{
    const int N = SCENE_NFFT, M = SCENE_RING - 1;
    int n = 0;
    while (n < N) {
        const int idx = (base + n) & M;
        int run = SCENE_RING - idx, i = 0;
        if (run > N - n) run = N - n;
        {
            float *o = &s->ola_h[idx][0];
            const float *w = s->window + n;
            for (; i < run; i++) {
                o[2 * i + 0] += hl[n + i] * w[i];
                o[2 * i + 1] += hr[n + i] * w[i];
            }
        }
        n += run;
    }
}

static size_t push_chunk(struct scene_state *s, const float *in, int frames, float *out,
                         size_t out_capacity, unsigned out_channels)
{
    const int N = SCENE_NFFT, H = SCENE_HOP, M = SCENE_RING - 1;      /* ring size is a power of two */
    const struct scene_config *cfg = &s->cfg;
    float *tin = s->fft_scratch + 2 * N, *tsub = s->fft_scratch + 4 * N, *trear = s->fft_scratch + 6 * N;   /* time-domain pairs: in [2N,4N), outs [4N,6N) [6N,8N) */
    size_t n_out = 0;
    int i, n;

    for (i = 0; i < frames; i++) {                                  /* pad-index space, modulo the ring */
        s->inbuf[s->in_head][0] = in[2 * i];
        s->inbuf[s->in_head][1] = in[2 * i + 1];
        s->in_head = (s->in_head + 1) & M;
        s->in_count++;
    }
    /* frame t needs pad[tH, tH + N): the oldest unconsumed sample is its first one */
    while (s->in_count >= N) {
        const int t = s->next_frame;
        const int base = (s->in_head - s->in_count) & M;
        /* analysis: both channels of the windowed frame through one complex FFT */
        window_frame(s, base, tin, tin + N);
        scene_rfft1024_pair(tin, tin + N, s->XL, s->XR, s->fft_scratch);
        scene_engine_frame(s, s->XL, s->XR, t);
        /* synthesis: (subL, subR) and (rearL, rearR) each through one inverse, irfft * window, overlap-add */
        scene_irfft1024_pair(s->subL, s->subR, tsub, tsub + N, s->fft_scratch);
        scene_irfft1024_pair(s->rearL, s->rearR, trear, trear + N, s->fft_scratch);
        ola_frame(s, base, tsub, tsub + N, trear, trear + N);
        if (s->centre_on) {                                         /* C: one more inverse into the free sub buffer */
            scene_irfft1024(s->ctrX, tsub, s->fft_scratch);
            for (n = 0; n < N; n++) s->ola_c[(base + n) & M] += tsub[n] * s->window[n];
        }
        if (out_channels == 8u && s->height_gain > 0.0f) {          /* TFL/TFR: one pair inverse into the free sub buffer */
            scene_irfft1024_pair(s->htL, s->htR, tsub, tsub + N, s->fft_scratch);
            ola_height_frame(s, base, tsub, tsub + N);
        }
        /* pad indices [tH, (t+1)H) are final now (the last covering frame is t); the window-power sum
         * of the sine window at hop N/4 is the constant 2. The first N/H hops are the pad: not emitted. */
        if (out_channels == 6u && t >= N / H && !s->delay_rear && !s->delay_front &&
            !(cfg->bleed_cancel > 0.0f && s->blen > 0) &&
            n_out + (size_t)H <= out_capacity) {
            emit_hop(s, base, out + 6 * n_out);
            n_out += (size_t)H;
        } else
        for (n = 0; n < H; n++) {
            const int idx = (base + n) & M;
            if (t >= N / H) {
                float fl = s->inbuf[idx][0] - s->ola[idx][0] / 2.0f;
                float fr = s->inbuf[idx][1] - s->ola[idx][1] / 2.0f;
                float rl = s->ola[idx][2] / 2.0f, rr = s->ola[idx][3] / 2.0f, c = s->ola_c[idx] / 2.0f;
                float hl = 0.0f, hr = 0.0f;
                if (out_channels == 8u) {
                    if (s->height_gain > 0.0f) {
                        s->height_was_on = 1;
                        hl = delay1(s->hdline_l, &s->hdpos_l, SCENE_HEIGHT_DELAY_L, s->ola_h[idx][0] * 0.5f);
                        hl = allpass1(s->hap1_l, &s->happos_l1, SCENE_HEIGHT_AP1_L,  0.58f, hl);
                        hl = allpass1(s->hap2_l, &s->happos_l2, SCENE_HEIGHT_AP2_L, -0.52f, hl);
                        hr = delay1(s->hdline_r, &s->hdpos_r, SCENE_HEIGHT_DELAY_R, s->ola_h[idx][1] * 0.5f);
                        hr = allpass1(s->hap1_r, &s->happos_r1, SCENE_HEIGHT_AP1_R, -0.58f, hr);
                        hr = allpass1(s->hap2_r, &s->happos_r2, SCENE_HEIGHT_AP2_R,  0.52f, hr);
                    } else if (s->height_was_on) {
                        memset(s->hdline_l, 0, sizeof s->hdline_l);
                        memset(s->hdline_r, 0, sizeof s->hdline_r);
                        memset(s->hap1_l, 0, sizeof s->hap1_l);
                        memset(s->hap2_l, 0, sizeof s->hap2_l);
                        memset(s->hap1_r, 0, sizeof s->hap1_r);
                        memset(s->hap2_r, 0, sizeof s->hap2_r);
                        memset(s->ola_h, 0, sizeof s->ola_h);
                        s->hdpos_l = s->hdpos_r = s->happos_l1 = s->happos_l2 = s->happos_r1 = s->happos_r2 = 0;
                        s->height_was_on = 0;
                    }
                }
                if (s->delay_rear)       delay2(s->dline, &s->dpos, s->dlen, &rl, &rr);
                else if (s->delay_front) delay2(s->dline, &s->dpos, s->dlen, &fl, &fr);
                if (cfg->bleed_cancel > 0.0f && s->blen > 0) {      /* delayed front->rear bleed cancel (0-offset is applied in output_quad above hp_hz) */
                    float bl = fl, br = fr;
                    delay2(s->bline, &s->bpos, s->blen, &bl, &br);
                    rl = rl - cfg->bleed_cancel * bl; rr = rr - cfg->bleed_cancel * br;
                }
                if (n_out < out_capacity) {                         /* ponytail: a full output buffer drops the sample; out_capacity >= frames + SCENE_HOP never does */
                    float *o = out + out_channels * n_out;
                    o[0] = fl; o[1] = fr; o[2] = c; o[3] = 0.0f; o[4] = rl; o[5] = rr;
                    if (out_channels == 8u) { o[6] = hl; o[7] = hr; }
                    n_out++;
                }
            }
            s->ola[idx][0] = s->ola[idx][1] = s->ola[idx][2] = s->ola[idx][3] = s->ola_c[idx] = 0.0f;
            if (out_channels == 8u) s->ola_h[idx][0] = s->ola_h[idx][1] = 0.0f;
        }
        s->in_count -= H;
        if (t < SCENE_RAMP_HOPS + 16)
            s->next_frame = t + 1;
    }
    return n_out;
}

size_t scene_engine_push_ex(struct scene_state *s, const float *in, size_t frames, float *out,
                            size_t out_capacity, unsigned out_channels)
{
    size_t n_out = 0;
    if (out_channels != 6u && out_channels != 8u) return 0;
    while (frames > 0) {                                            /* chunks of SCENE_MAX_BLOCK keep the ring from lapping itself */
        int n = frames > SCENE_MAX_BLOCK ? SCENE_MAX_BLOCK : (int)frames;
        n_out += push_chunk(s, in, n, out + out_channels * n_out, out_capacity - n_out, out_channels);
        in += 2 * n;
        frames -= (size_t)n;
    }
    return n_out;
}

size_t scene_engine_push(struct scene_state *s, const float *in, size_t frames, float *out, size_t out_capacity)
{
    return scene_engine_push_ex(s, in, frames, out, out_capacity, 6u);
}

size_t scene_engine_flush(struct scene_state *s, float *out, size_t out_capacity)
{
    static const float zeros[2 * SCENE_HOP];
    size_t n_out = 0;
    int i;
    for (i = 0; i < SCENE_NFFT / SCENE_HOP; i++)
        n_out += push_chunk(s, zeros, SCENE_HOP, out + 6 * n_out, out_capacity - n_out, 6u);
    return n_out;
}

/* ----------------------------------------------------------------------------- test hook
 * scene_phase_table() is a different random stream than numpy's PCG64 (any static uniform phase does
 * the job), so the golden stream comparison loads the Python's raw phase_table() tables (functions.npz
 * phL/phR) and re-applies the engine's same-sign override. Test only; not in scene_engine.h. */
void scene_engine_test_set_phase(struct scene_state *s, const scene_cpx *phL, const scene_cpx *phR)
{
    int k;
    for (k = 0; k < SCENE_BINS; k++) {
        s->phL[k] = phL[k]; s->phR[k] = phR[k];
        if (s->same_sign[k]) { s->phL[k].re = 1.0f; s->phL[k].im = 0.0f; s->phR[k] = s->phL[k]; }
    }
}
