#!/usr/bin/env python3
"""True-source conditional linear FRAME operator for hook/audio/scene_engine.c.

Extends centre_replay.py to include scene_engine_frame's upstream rear
subtraction, front anchor, wide_pair, front_side_keep, and zero-offset
bleed_cancel_quad effects via a private instrumented copy of scene_engine.c
compiled with unchanged scene_engine_math.c and scene_clusters.c.

This is a FRAME-level operator (1024-sample sine STFT, hop 256, two-hop control
rows); time-domain streaming, delayed bleed (blen > 0), dynamics/swells, cabin
guards, amp model, and production native export are explicitly excluded.

Channels in [T, 5, 513] outputs are ordered: (subL, subR, rearL, rearR, ctrX).
Remaining front spectra are (XL - subL, XR - subR).
Capture globals make each compiled library serial-only. Diagnostics named
anchor/gate_g are legacy post-frame states; *_used reports actual frame controls.
"""
from dataclasses import dataclass
import ctypes
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile

import numpy as np

CHANNEL_NAMES = ('subL', 'subR', 'rearL', 'rearR', 'ctrX')
NFFT = 1024
HOP = 256
BINS = NFFT // 2 + 1  # 513


class SceneConfig(ctypes.Structure):
    """Exact ABI mirror of struct scene_config in hook/audio/scene_engine.h."""
    _fields_ = [
        ('n_fft', ctypes.c_int),
        ('hop', ctypes.c_int),
        ('tau_stats_ms', ctypes.c_float),
        ('tau_fast_ms', ctypes.c_float),
        ('tau_dir_ms', ctypes.c_float),
        ('erb_pool', ctypes.c_int),
        ('pan_lo', ctypes.c_float),
        ('pan_hi', ctypes.c_float),
        ('tau_slow_ms', ctypes.c_float),
        ('release_ms', ctypes.c_float),
        ('fast_protect', ctypes.c_int),
        ('cluster', ctypes.c_int),
        ('hist_tau_s', ctypes.c_float),
        ('pick_every_s', ctypes.c_float),
        ('admit_s', ctypes.c_float),
        ('admit_mass', ctypes.c_float),
        ('drop_mass', ctypes.c_float),
        ('drop_s', ctypes.c_float),
        ('min_abs_pan', ctypes.c_float),
        ('peak_sep', ctypes.c_float),
        ('k_max', ctypes.c_int),
        ('centre_tau_s', ctypes.c_float),
        ('centre_slew_per_s', ctypes.c_float),
        ('ramp_s', ctypes.c_float),
        ('sigma_min', ctypes.c_float),
        ('member_mass', ctypes.c_int),
        ('sigma_max', ctypes.c_float),
        ('front_floor', ctypes.c_float),
        ('theta_max_deg', ctypes.c_float),
        ('unmix', ctypes.c_int),
        ('unmix_lambda', ctypes.c_float),
        ('alpha', ctypes.c_float),
        ('energy_conserving', ctypes.c_int),
        ('front_follows_slow', ctypes.c_int),
        ('ambient_gain', ctypes.c_float),
        ('ambient_gain_lowmid', ctypes.c_float),
        ('surround', ctypes.c_float),
        ('air_db', ctypes.c_float),
        ('hp_hz', ctypes.c_float),
        ('same_sign_below_hz', ctypes.c_float),
        ('side_lp_hz', ctypes.c_float),
        ('decorrelate_ambient', ctypes.c_int),
        ('rear_delay_ms', ctypes.c_float),
        ('bleed_cancel', ctypes.c_float),
        ('bleed_cancel_offset_ms', ctypes.c_float),
        ('front_keep_db', ctypes.c_float),
        ('wide_pair', ctypes.c_int),
        ('wide_pair_alpha', ctypes.c_float),
        ('wide_env_tau_ms', ctypes.c_float),
        ('duck_depth', ctypes.c_float),
        ('inst_alpha', ctypes.c_float),
        ('inst_attack_ms', ctypes.c_float),
        ('inst_release_ms', ctypes.c_float),
        ('inst_mask_nfft', ctypes.c_int),
        ('inst_mask_hop', ctypes.c_int),
        ('inst_gamma', ctypes.c_float),
        ('inst_thresh', ctypes.c_float),
        ('inst_gamma_lo', ctypes.c_float),
        ('inst_gamma_split_hz', ctypes.c_float),
        ('memory_boost', ctypes.c_float),
        ('memory_s', ctypes.c_float),
        ('inst_long_tau_s', ctypes.c_float),
        ('inst_long_lo', ctypes.c_float),
        ('inst_long_hi', ctypes.c_float),
        ('duck_from_mask', ctypes.c_int),
        ('duck_attack_ms', ctypes.c_float),
        ('duck_release_ms', ctypes.c_float),
        ('seed', ctypes.c_int),
        ('duck_obj_ratio', ctypes.c_float),
    ]


class FrameReplayOpts(ctypes.Structure):
    """State-level controls not carried in struct scene_config."""
    _fields_ = [
        ('centre_frac', ctypes.c_float),
        ('vocal_attack_ms', ctypes.c_float),
        ('front_side_keep', ctypes.c_float),
        ('place_commit', ctypes.c_float),
        ('amb_uncold', ctypes.c_float),
        ('tx_scale', ctypes.c_float),
        ('centre_scale', ctypes.c_float),
        ('gate_on', ctypes.c_int),
    ]


PRE_DECLARATIONS = r'''
#include <stddef.h>
#include <stdint.h>

static int fr_capture_hook = 0;
static void *fr_pre_state = NULL;
static void *fr_pre_fc = NULL;
static void *fr_pre_sc = NULL;
static float *fr_pre_wide = NULL;

static int fr_mode = 0; /* 0 = normal, 1 = capture nonlinearities, 2 = replay frozen */
static float *fr_scl = NULL;
static float *fr_s_scl = NULL;
static float *fr_r_rat = NULL;
static float *fr_w = NULL;
static float *fr_g = NULL;
static int fr_scl_clip_cnt = 0;
static int fr_s_scl_clip_cnt = 0;
static int fr_r_rat_clip_cnt = 0;
static int fr_unmix_bin_cnt = 0;
static int fr_side_keep_bin_cnt = 0;
static int fr_voc_mbin[513];
'''

WRAPPER = r'''
#include <stdlib.h>

struct frame_replay_opts {
    float centre_frac;
    float vocal_attack_ms;
    float front_side_keep;
    float place_commit;
    float amb_uncold;
    float tx_scale;
    float centre_scale;
    int   gate_on;
};

struct frame_replay_ctx {
    struct scene_state *s;
    struct scene_state *s_pre;
    struct scene_state *s_v;
    struct scene_state *s_o;
    struct frame_ctx fc_pre;
    struct frame_scratch sc_pre, sc_v, sc_o;
    float wide_pre[SCENE_GROUPS_MAX];
    float cap_scl[SCENE_BINS];
    float cap_s_scl[SCENE_BINS];
    float cap_r_rat[SCENE_BINS];
    float cap_w[SCENE_BINS];
    float cap_g[SCENE_BINS];
    float centre_frac;
    int t_next;
};

int frame_replay_config_sizeof(void) { return (int)sizeof(struct scene_config); }
int frame_replay_opts_sizeof(void) { return (int)sizeof(struct frame_replay_opts); }

void frame_replay_default_opts(struct frame_replay_opts *opts)
{
    if (!opts) return;
    opts->centre_frac = 1.0f;
    opts->vocal_attack_ms = 30.0f;
    opts->front_side_keep = 0.0f;
    opts->place_commit = 0.0f;
    opts->amb_uncold = 0.0f;
    opts->tx_scale = 1.0f;
    opts->centre_scale = 1.0f;
    opts->gate_on = 1;
}

static void fr_redirect_scratch(const struct scene_state *src, const struct frame_scratch *sc_src,
                                struct scene_state *dst, struct frame_scratch *sc_dst)
{
    sc_dst->PN       = (float *)((char *)dst->fft_scratch + ((const char *)sc_src->PN - (const char *)src->fft_scratch));
    sc_dst->PS       = (float *)((char *)dst->fft_scratch + ((const char *)sc_src->PS - (const char *)src->fft_scratch));
    sc_dst->w_member = (float *)((char *)dst->fft_scratch + ((const char *)sc_src->w_member - (const char *)src->fft_scratch));
    sc_dst->q_b      = (float *)((char *)dst->fft_scratch + ((const char *)sc_src->q_b - (const char *)src->fft_scratch));
    sc_dst->a_scale  = (float *)((char *)dst->fft_scratch + ((const char *)sc_src->a_scale - (const char *)src->fft_scratch));
    sc_dst->pc_eff   = (float *)((char *)dst->fft_scratch + ((const char *)sc_src->pc_eff - (const char *)src->fft_scratch));
}

void *frame_replay_create(const struct scene_config *cfg, const struct frame_replay_opts *opts, const float *tx_top)
{
    struct frame_replay_ctx *ctx;
    struct scene_config local_cfg;
    struct frame_replay_opts local_opts;
    int k;

    if (cfg) local_cfg = *cfg;
    else scene_config_defaults(&local_cfg);
    if (opts) local_opts = *opts;
    else frame_replay_default_opts(&local_opts);

    ctx = (struct frame_replay_ctx *)calloc(1, sizeof *ctx);
    if (!ctx) return NULL;
    ctx->s     = (struct scene_state *)calloc(1, sizeof *ctx->s);
    ctx->s_pre = (struct scene_state *)calloc(1, sizeof *ctx->s_pre);
    ctx->s_v   = (struct scene_state *)calloc(1, sizeof *ctx->s_v);
    ctx->s_o   = (struct scene_state *)calloc(1, sizeof *ctx->s_o);
    if (!ctx->s || !ctx->s_pre || !ctx->s_v || !ctx->s_o) {
        free(ctx->s); free(ctx->s_pre); free(ctx->s_v); free(ctx->s_o); free(ctx);
        return NULL;
    }
    if ((((uintptr_t)ctx->s->fft_scratch & 15u) != ((uintptr_t)ctx->s_pre->fft_scratch & 15u)) ||
        (((uintptr_t)ctx->s->fft_scratch & 15u) != ((uintptr_t)ctx->s_v->fft_scratch & 15u)) ||
        (((uintptr_t)ctx->s->fft_scratch & 15u) != ((uintptr_t)ctx->s_o->fft_scratch & 15u))) {
        free(ctx->s); free(ctx->s_pre); free(ctx->s_v); free(ctx->s_o); free(ctx);
        return NULL;
    }
    if (scene_engine_init(ctx->s, &local_cfg) != 0) {
        free(ctx->s); free(ctx->s_pre); free(ctx->s_v); free(ctx->s_o); free(ctx);
        return NULL;
    }
    ctx->s->front_side_keep = local_opts.front_side_keep;
    ctx->s->place_commit    = local_opts.place_commit;
    ctx->s->amb_uncold      = local_opts.amb_uncold;
    ctx->s->tx_scale        = local_opts.tx_scale;
    ctx->s->centre_scale    = local_opts.centre_scale;
    ctx->s->gate_on         = local_opts.gate_on ? 1 : 0;
    scene_engine_set_vocal_attack_ms(ctx->s, local_opts.vocal_attack_ms);
    if (tx_top) {
        for (k = 0; k < SCENE_BINS; k++) ctx->s->tx_top[k] = tx_top[k];
    }
    ctx->centre_frac = local_opts.centre_frac > 0.0f
        ? (local_opts.centre_frac < 1.0f ? local_opts.centre_frac : 1.0f) : 0.0f;
    ctx->t_next = 0;
    return ctx;
}

void frame_replay_destroy(void *p)
{
    struct frame_replay_ctx *ctx = (struct frame_replay_ctx *)p;
    if (!ctx) return;
    free(ctx->s);
    free(ctx->s_pre);
    free(ctx->s_v);
    free(ctx->s_o);
    free(ctx);
}

int frame_replay_t_next(const void *p)
{
    const struct frame_replay_ctx *ctx = (const struct frame_replay_ctx *)p;
    return ctx ? ctx->t_next : -1;
}

static int fr_set_vocal(struct scene_state *s, const float *voc, const float *oth, const float *own,
                        int voc_bins, float frac)
{
    int i, k;
    s->centre_frac = frac > 0.0f ? (frac < 1.0f ? frac : 1.0f) : 0.0f;
    if (!voc || voc_bins <= 0) {
        s->have_voc = 0;
        return 0;
    }
    if (voc_bins != 129 && voc_bins != 257) return -1;
    for (i = 0; i < voc_bins; i++) {
        s->voc_row[i] = voc[i];
        s->oth_row[i] = oth ? oth[i] : 0.0f;
        s->own_row[i] = own ? own[i] : voc[i];
    }
    for (i = voc_bins; i < SCENE_MASK_BINS_MAX; i++) {
        s->voc_row[i] = 0.0f;
        s->oth_row[i] = 0.0f;
        s->own_row[i] = 0.0f;
    }
    if (voc_bins == 129) {
        for (k = 0; k < SCENE_BINS; k++)
            fr_voc_mbin[k] = k < 129 ? k : 129;
    } else {
        const float step = (float)SCENE_SR / 512.0f;
        for (k = 0; k < SCENE_BINS; k++) {
            int m = round_half_even(s->freqs[k] / step);
            fr_voc_mbin[k] = m < 256 ? m : 256;
        }
    }
    s->have_voc = 1;
    return 0;
}

static void fr_write_out5(scene_cpx *dst, const struct scene_state *s, int centre_on)
{
    memcpy(dst,                s->subL,  SCENE_BINS * sizeof(scene_cpx));
    memcpy(dst + SCENE_BINS,   s->subR,  SCENE_BINS * sizeof(scene_cpx));
    memcpy(dst + 2*SCENE_BINS, s->rearL, SCENE_BINS * sizeof(scene_cpx));
    memcpy(dst + 3*SCENE_BINS, s->rearR, SCENE_BINS * sizeof(scene_cpx));
    if (centre_on)
        memcpy(dst + 4*SCENE_BINS, s->ctrX, SCENE_BINS * sizeof(scene_cpx));
    else
        memset(dst + 4*SCENE_BINS, 0, SCENE_BINS * sizeof(scene_cpx));
}

static void fr_replay_stem(struct frame_replay_ctx *ctx, struct scene_state *s_stem,
                           struct frame_scratch *sc_stem, const scene_cpx *XL, const scene_cpx *XR,
                           int centre_on)
{
    const int F = ctx->s_pre->F;
    int k;

    memcpy(s_stem, ctx->s_pre, sizeof *s_stem);
    fr_redirect_scratch(ctx->s_pre, &ctx->sc_pre, s_stem, sc_stem);

    fr_mode = 2;
    fr_scl = ctx->cap_scl;
    fr_s_scl = ctx->cap_s_scl;
    fr_r_rat = ctx->cap_r_rat;
    for (k = 0; k + 4 <= F; k += 4)
        output_quad(s_stem, sc_stem, &ctx->fc_pre, XL, XR, ctx->wide_pre, k, 4);
    if (k < F)
        output_quad(s_stem, sc_stem, &ctx->fc_pre, XL, XR, ctx->wide_pre, k, F - k);
    fr_mode = 0;

    if (centre_on) {
        for (k = 0; k < F; k++) {
            const float mr = 0.5f * ((XL[k].re - s_stem->subL[k].re) + (XR[k].re - s_stem->subR[k].re));
            const float mi = 0.5f * ((XL[k].im - s_stem->subL[k].im) + (XR[k].im - s_stem->subR[k].im));
            const float w = ctx->cap_w[k], g = ctx->cap_g[k];
            s_stem->subL[k].re += w * mr; s_stem->subL[k].im += w * mi;
            s_stem->subR[k].re += w * mr; s_stem->subR[k].im += w * mi;
            s_stem->ctrX[k].re = g * mr;  s_stem->ctrX[k].im = g * mi;
        }
    } else {
        memset(s_stem->ctrX, 0, sizeof s_stem->ctrX);
    }

    if (s_stem->cfg.bleed_cancel > 0.0f && s_stem->blen == 0) {
        for (k = 0; k + 4 <= F; k += 4) bleed_cancel_quad(s_stem, XL, XR, k, 4);
        if (k < F) bleed_cancel_quad(s_stem, XL, XR, k, F - k);
    }
}

int frame_replay_step(void *p, int frames,
                      const scene_cpx *v_spec, const scene_cpx *o_spec, const scene_cpx *mix_spec,
                      const float *rear_elig, const float *rear_prot,
                      const float *vocal_rows, int voc_bins,
                      scene_cpx *mix_out, scene_cpx *v_out, scene_cpx *o_out,
                      float *diag_vec, float *diag_scalar)
{
    struct frame_replay_ctx *ctx = (struct frame_replay_ctx *)p;
    int t_start, i, k;

    if (!ctx || frames < 0) return -1;
    if (frames == 0) return 0;
    t_start = ctx->t_next;

    for (i = 0; i < frames; i++) {
        const int t = ctx->t_next;
        const int ctrl_idx = (t / 2) - (t_start / 2);
        const scene_cpx *VL = v_spec + i * 2 * SCENE_BINS, *VR = VL + SCENE_BINS;
        const scene_cpx *OL = o_spec + i * 2 * SCENE_BINS, *OR = OL + SCENE_BINS;
        const scene_cpx *ML = mix_spec + i * 2 * SCENE_BINS, *MR = ML + SCENE_BINS;

        if (rear_elig || rear_prot) {
            scene_engine_set_mask(ctx->s,
                                  rear_elig ? rear_elig + ctrl_idx * 257 : NULL,
                                  rear_prot ? rear_prot + ctrl_idx * 257 : NULL,
                                  257);
        } else {
            ctx->s->have_mask = 0;
        }
        if (fr_set_vocal(ctx->s,
                         vocal_rows ? vocal_rows + ctrl_idx * 3 * voc_bins : NULL,
                         vocal_rows ? vocal_rows + ctrl_idx * 3 * voc_bins + voc_bins : NULL,
                         vocal_rows ? vocal_rows + ctrl_idx * 3 * voc_bins + 2 * voc_bins : NULL,
                         voc_bins, ctx->centre_frac) != 0) {
            return -2;
        }

        for (k = 0; k < SCENE_BINS; k++) {
            ctx->cap_scl[k] = 1.0f;
            ctx->cap_s_scl[k] = 1.0f;
            ctx->cap_r_rat[k] = 1.0f;
            ctx->cap_w[k] = 0.0f;
            ctx->cap_g[k] = 0.0f;
        }

        fr_capture_hook = 1;
        fr_pre_state = ctx->s_pre;
        fr_pre_fc = &ctx->fc_pre;
        fr_pre_sc = &ctx->sc_pre;
        fr_pre_wide = ctx->wide_pre;
        fr_mode = 1;
        fr_scl = ctx->cap_scl;
        fr_s_scl = ctx->cap_s_scl;
        fr_r_rat = ctx->cap_r_rat;
        fr_w = ctx->cap_w;
        fr_g = ctx->cap_g;
        fr_scl_clip_cnt = 0;
        fr_s_scl_clip_cnt = 0;
        fr_r_rat_clip_cnt = 0;
        fr_unmix_bin_cnt = 0;
        fr_side_keep_bin_cnt = 0;

        scene_engine_frame(ctx->s, ML, MR, t);

        fr_capture_hook = 0;
        fr_mode = 0;
        fr_scl = NULL;
        fr_s_scl = NULL;
        fr_r_rat = NULL;
        fr_w = NULL;
        fr_g = NULL;

        fr_write_out5(mix_out + i * 5 * SCENE_BINS, ctx->s, ctx->s->centre_on);

        fr_replay_stem(ctx, ctx->s_v, &ctx->sc_v, VL, VR, ctx->s->centre_on);
        fr_write_out5(v_out + i * 5 * SCENE_BINS, ctx->s_v, ctx->s->centre_on);

        fr_replay_stem(ctx, ctx->s_o, &ctx->sc_o, OL, OR, ctx->s->centre_on);
        fr_write_out5(o_out + i * 5 * SCENE_BINS, ctx->s_o, ctx->s->centre_on);

        if (diag_vec) {
            float *dv = diag_vec + i * 6 * SCENE_BINS;
            memcpy(dv,                ctx->cap_scl,      SCENE_BINS * sizeof(float));
            memcpy(dv + SCENE_BINS,   ctx->cap_s_scl,    SCENE_BINS * sizeof(float));
            memcpy(dv + 2*SCENE_BINS, ctx->cap_r_rat,    SCENE_BINS * sizeof(float));
            memcpy(dv + 3*SCENE_BINS, ctx->cap_w,        SCENE_BINS * sizeof(float));
            memcpy(dv + 4*SCENE_BINS, ctx->cap_g,        SCENE_BINS * sizeof(float));
            memcpy(dv + 5*SCENE_BINS, ctx->s->cold_bin,  SCENE_BINS * sizeof(float));
        }
        if (diag_scalar) {
            float *ds = diag_scalar + i * 18;
            ds[0] = ctx->s->anchor[0];
            ds[1] = ctx->s->anchor[1];
            ds[2] = ctx->s->anchor[2];
            ds[3] = ctx->s->gate_g;
            ds[4] = (float)ctx->s->gate_state;
            ds[5] = ctx->s->voc_band;
            ds[6] = ctx->s->e_dif;
            ds[7] = ctx->s->e_sum;
            ds[8] = (float)ctx->s->centre_on;
            ds[9]  = (float)fr_scl_clip_cnt;
            ds[10] = (float)fr_s_scl_clip_cnt;
            ds[11] = (float)fr_r_rat_clip_cnt;
            ds[12] = (float)fr_unmix_bin_cnt;
            ds[13] = (float)fr_side_keep_bin_cnt;
            ds[14] = ctx->s_pre->gate_g;
            ds[15] = ctx->s_pre->anchor[0];
            ds[16] = ctx->s_pre->anchor[1];
            ds[17] = ctx->s_pre->anchor[2];
        }
        ctx->t_next = t + 1;
    }
    return 0;
}
'''


def _instrument_scene_engine(src_text: str) -> str:
    replacements = [
        (
            'scl = v4_min(one, v4_sqrt(v4_div(e_bin, e_s)));',
            'if (fr_mode == 2) {\n'
            '            scl = v4_ld_n(fr_scl + k, n);\n'
            '        } else {\n'
            '            scl = v4_min(one, v4_sqrt(v4_div(e_bin, e_s)));\n'
            '            if (fr_mode == 1) {\n'
            '                int li;\n'
            '                v4_st_n(fr_scl + k, scl, n);\n'
            '                fr_unmix_bin_cnt += n;\n'
            '                for (li = 0; li < n; li++) if (v4_lane(scl, li) < 1.0f) fr_scl_clip_cnt++;\n'
            '            }\n'
            '        }',
        ),
        (
            '        const scene_v4 s_scl = v4_sel(over, v4_div(max_a, v4_add(v4_max0(frac), v4_s(1e-6f))), one);\n'
            '        const scene_v4 r_rat = v4_sel(over, v4_min(one, v4_div(v4_conserving(max_a),\n'
            '                                      v4_add(v4_conserving(v4_clip01(frac)), v4_s(1e-6f)))), one);',
            '        const scene_v4 s_scl = fr_mode == 2 ? v4_ld_n(fr_s_scl + k, n)\n'
            '            : v4_sel(over, v4_div(max_a, v4_add(v4_max0(frac), v4_s(1e-6f))), one);\n'
            '        const scene_v4 r_rat = fr_mode == 2 ? v4_ld_n(fr_r_rat + k, n)\n'
            '            : v4_sel(over, v4_min(one, v4_div(v4_conserving(max_a),\n'
            '                                          v4_add(v4_conserving(v4_clip01(frac)), v4_s(1e-6f)))), one);\n'
            '        if (fr_mode == 1) {\n'
            '            int li;\n'
            '            v4_st_n(fr_s_scl + k, s_scl, n);\n'
            '            v4_st_n(fr_r_rat + k, r_rat, n);\n'
            '            fr_side_keep_bin_cnt += n;\n'
            '            for (li = 0; li < n; li++) {\n'
            '                if (v4_lane(s_scl, li) < 1.0f) fr_s_scl_clip_cnt++;\n'
            '                if (v4_lane(r_rat, li) < 1.0f) fr_r_rat_clip_cnt++;\n'
            '            }\n'
            '        }',
        ),
        ('s->voc_row[s->mbin[k]]', 's->voc_row[fr_voc_mbin[k]]'),
        ('s->oth_row[s->mbin[k]]', 's->oth_row[fr_voc_mbin[k]]'),
        ('s->own_row[s->mbin[k]]', 's->own_row[fr_voc_mbin[k]]'),
        (
            'g = sqrtf(2.0f * w * (2.0f - w));',
            'g = sqrtf(2.0f * w * (2.0f - w));\n'
            '        if (fr_w) fr_w[k] = w;\n'
            '        if (fr_g) fr_g[k] = g;',
        ),
        (
            '    for (k = 0; k + 4 <= F; k += 4) output_quad(s, &sc, &fc, XL, XR, wide, k, 4);',
            '    if (fr_capture_hook) {\n'
            '        struct scene_state *ps = (struct scene_state *)fr_pre_state;\n'
            '        struct frame_ctx *pfc = (struct frame_ctx *)fr_pre_fc;\n'
            '        struct frame_scratch *psc = (struct frame_scratch *)fr_pre_sc;\n'
            '        memcpy(ps, s, sizeof *s);\n'
            '        *pfc = fc;\n'
            '        if (cfg->wide_pair) memcpy(fr_pre_wide, wide, sizeof wide);\n'
            '        else memset(fr_pre_wide, 0, sizeof wide);\n'
            '        psc->PN       = (float *)((char *)ps->fft_scratch + ((const char *)sc.PN - (const char *)s->fft_scratch));\n'
            '        psc->PS       = (float *)((char *)ps->fft_scratch + ((const char *)sc.PS - (const char *)s->fft_scratch));\n'
            '        psc->w_member = (float *)((char *)ps->fft_scratch + ((const char *)sc.w_member - (const char *)s->fft_scratch));\n'
            '        psc->q_b      = (float *)((char *)ps->fft_scratch + ((const char *)sc.q_b - (const char *)s->fft_scratch));\n'
            '        psc->a_scale  = (float *)((char *)ps->fft_scratch + ((const char *)sc.a_scale - (const char *)s->fft_scratch));\n'
            '        psc->pc_eff   = (float *)((char *)ps->fft_scratch + ((const char *)sc.pc_eff - (const char *)s->fft_scratch));\n'
            '    }\n'
            '    for (k = 0; k + 4 <= F; k += 4) output_quad(s, &sc, &fc, XL, XR, wide, k, 4);',
        ),
    ]
    out = src_text
    for needle, repl in replacements:
        count = out.count(needle)
        if count != 1:
            raise RuntimeError(f'Expected unique needle (got {count}): {needle!r}')
        out = out.replace(needle, repl, 1)
    return PRE_DECLARATIONS + out + WRAPPER


def build(source=None, out=None):
    """Generate private instrumented C and compile shared library outside the repo."""
    if source is None:
        source = Path(__file__).resolve().parents[2] / 'hook/audio'
    else:
        source = Path(source).resolve()
    if out is None:
        out = Path(tempfile.mkdtemp(prefix='frame_replay_')).resolve()
    else:
        out = Path(out).resolve()
        out.mkdir(parents=True, exist_ok=True)

    text = _instrument_scene_engine((source / 'scene_engine.c').read_text())
    generated = out / 'frame_replay_generated.c'
    generated.write_text(text)
    library = out / ('frame_replay.dylib' if sys.platform == 'darwin' else 'frame_replay.so')
    subprocess.run(
        [
            'cc', '-O2', '-std=gnu99', '-ffp-contract=off', '-fPIC', '-shared',
            '-I' + str(source),
            str(generated),
            str(source / 'scene_engine_math.c'),
            str(source / 'scene_clusters.c'),
            '-lm', '-o', str(library),
        ],
        check=True,
    )
    hash_files = [
        source / 'scene_engine.c',
        source / 'scene_engine.h',
        source / 'scene_engine_math.c',
        source / 'scene_clusters.c',
        source / 'scene_clusters.h',
        source / 'scene_simd.h',
        source / 'scene_fft.h',
        Path(__file__).resolve(),
        generated,
    ]
    (out / 'source_hashes.json').write_text(
        json.dumps({str(p.name): hashlib.sha256(p.read_bytes()).hexdigest() for p in hash_files}, indent=2) + '\n'
    )

    lib = ctypes.CDLL(str(library))
    f32_p = ctypes.POINTER(ctypes.c_float)

    lib.scene_config_defaults.argtypes = [ctypes.POINTER(SceneConfig)]
    lib.scene_config_defaults.restype = None

    lib.frame_replay_config_sizeof.argtypes = []
    lib.frame_replay_config_sizeof.restype = ctypes.c_int

    lib.frame_replay_opts_sizeof.argtypes = []
    lib.frame_replay_opts_sizeof.restype = ctypes.c_int

    lib.frame_replay_default_opts.argtypes = [ctypes.POINTER(FrameReplayOpts)]
    lib.frame_replay_default_opts.restype = None

    lib.frame_replay_create.argtypes = [
        ctypes.POINTER(SceneConfig),
        ctypes.POINTER(FrameReplayOpts),
        f32_p,
    ]
    lib.frame_replay_create.restype = ctypes.c_void_p

    lib.frame_replay_destroy.argtypes = [ctypes.c_void_p]
    lib.frame_replay_destroy.restype = None

    lib.frame_replay_t_next.argtypes = [ctypes.c_void_p]
    lib.frame_replay_t_next.restype = ctypes.c_int

    lib.frame_replay_step.argtypes = [
        ctypes.c_void_p,
        ctypes.c_int,
        f32_p, f32_p, f32_p,
        f32_p, f32_p,
        f32_p, ctypes.c_int,
        f32_p, f32_p, f32_p,
        f32_p, f32_p,
    ]
    lib.frame_replay_step.restype = ctypes.c_int

    assert lib.frame_replay_config_sizeof() == ctypes.sizeof(SceneConfig), (
        f'SceneConfig ABI mismatch: C={lib.frame_replay_config_sizeof()} py={ctypes.sizeof(SceneConfig)}'
    )
    assert lib.frame_replay_opts_sizeof() == ctypes.sizeof(FrameReplayOpts), (
        f'FrameReplayOpts ABI mismatch: C={lib.frame_replay_opts_sizeof()} py={ctypes.sizeof(FrameReplayOpts)}'
    )
    lib._build_dir = out
    return lib


def default_config(lib, **overrides) -> SceneConfig:
    """Return SceneConfig populated with actual C scene_config_defaults plus overrides."""
    cfg = SceneConfig()
    lib.scene_config_defaults(ctypes.byref(cfg))
    valid = {name for name, _ in SceneConfig._fields_}
    for k, v in overrides.items():
        if k not in valid:
            raise KeyError(f'Unknown scene_config field: {k!r}')
        setattr(cfg, k, v)
    return cfg


def default_opts(lib, **overrides) -> FrameReplayOpts:
    """Return FrameReplayOpts populated with defaults plus overrides."""
    opts = FrameReplayOpts()
    lib.frame_replay_default_opts(ctypes.byref(opts))
    valid = {name for name, _ in FrameReplayOpts._fields_}
    for k, v in overrides.items():
        if k not in valid:
            raise KeyError(f'Unknown FrameReplayOpts field: {k!r}')
        setattr(opts, k, int(v) if k == 'gate_on' else v)
    return opts


def _as_f32_ptr(arr):
    if arr is None:
        return ctypes.POINTER(ctypes.c_float)()
    return arr.ctypes.data_as(ctypes.POINTER(ctypes.c_float))


def compute_checks(v_spec, o_spec, mix_spec, mix_out, v_out, o_out) -> dict:
    """Compare actual C mixture outputs against sum of independent V/O replays."""
    if len(mix_out) == 0:
        return {
            'finite': True,
            'max_abs_err': 0.0,
            'rel_err_mix': 0.0,
            'rel_err_sources': 0.0,
            'front_max_abs_err': 0.0,
            'front_rel_sources': 0.0,
            'per_channel_max_abs': {name: 0.0 for name in CHANNEL_NAMES},
            'per_channel_rel_sources': {name: 0.0 for name in CHANNEL_NAMES},
        }
    finite = bool(np.isfinite(mix_out).all() and np.isfinite(v_out).all() and np.isfinite(o_out).all())
    recombined = v_out + o_out
    diff = mix_out - recombined
    abs_diff = np.abs(diff)
    max_abs = float(np.max(abs_diff))
    mix_scale = max(float(np.max(np.abs(mix_out))), 1e-12)
    src_scale = max(float(np.max(np.abs(v_out))), float(np.max(np.abs(o_out))), mix_scale, 1e-12)
    per_ch_abs = {name: float(np.max(abs_diff[:, c])) for c, name in enumerate(CHANNEL_NAMES)}
    per_ch_rel = {
        name: per_ch_abs[name] / max(
            float(np.max(np.abs(v_out[:, c]))),
            float(np.max(np.abs(o_out[:, c]))),
            float(np.max(np.abs(mix_out[:, c]))),
            1e-12,
        )
        for c, name in enumerate(CHANNEL_NAMES)
    }
    front_mix = mix_spec - mix_out[:, :2]
    front_recon = (v_spec - v_out[:, :2]) + (o_spec - o_out[:, :2])
    front_abs = float(np.max(np.abs(front_mix - front_recon)))
    front_scale = max(
        float(np.max(np.abs(v_spec))),
        float(np.max(np.abs(o_spec))),
        float(np.max(np.abs(front_mix))),
        1e-12,
    )
    return {
        'finite': finite,
        'max_abs_err': max_abs,
        'rel_err_mix': max_abs / mix_scale,
        'rel_err_sources': max_abs / src_scale,
        'front_max_abs_err': front_abs,
        'front_rel_sources': front_abs / front_scale,
        'per_channel_max_abs': per_ch_abs,
        'per_channel_rel_sources': per_ch_rel,
    }


@dataclass
class FrameReplayResult:
    mix_out: np.ndarray
    v_out: np.ndarray
    o_out: np.ndarray
    checks: dict
    diag: dict | None = None


class FrameReplaySession:
    """Persistent multi-frame scene_engine_frame replay session."""

    def __init__(
        self,
        lib,
        *,
        cfg: SceneConfig | None = None,
        cfg_overrides: dict | None = None,
        opts: FrameReplayOpts | None = None,
        centre_frac: float = 1.0,
        vocal_attack_ms: float = 30.0,
        gate_on: bool = True,
        front_side_keep: float = 0.0,
        place_commit: float = 0.0,
        amb_uncold: float = 0.0,
        tx_scale: float = 1.0,
        centre_scale: float = 1.0,
        tx_top: np.ndarray | None = None,
    ):
        self.lib = lib
        if cfg is None:
            cfg = default_config(lib, **(cfg_overrides or {}))
        elif cfg_overrides:
            raise ValueError('Pass either cfg or cfg_overrides, not both')
        if opts is None:
            opts = default_opts(
                lib,
                centre_frac=centre_frac,
                vocal_attack_ms=vocal_attack_ms,
                front_side_keep=front_side_keep,
                place_commit=place_commit,
                amb_uncold=amb_uncold,
                tx_scale=tx_scale,
                centre_scale=centre_scale,
                gate_on=int(bool(gate_on)),
            )
        tx_top_arr = None
        if tx_top is not None:
            tx_top_arr = np.ascontiguousarray(tx_top, dtype=np.float32)
            if tx_top_arr.shape != (BINS,):
                raise ValueError(f'tx_top must have shape ({BINS},), got {tx_top_arr.shape}')
        self.cfg = cfg
        self.opts = opts
        self._ctx = lib.frame_replay_create(ctypes.byref(cfg), ctypes.byref(opts), _as_f32_ptr(tx_top_arr))
        if not self._ctx:
            raise RuntimeError('frame_replay_create failed (unsupported scene_config?)')

    @property
    def t_next(self) -> int:
        if not self._ctx:
            raise RuntimeError('FrameReplaySession is closed')
        return int(self.lib.frame_replay_t_next(self._ctx))

    def close(self):
        if getattr(self, '_ctx', None):
            self.lib.frame_replay_destroy(self._ctx)
            self._ctx = None

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc, tb):
        self.close()

    def __del__(self):
        self.close()

    def step(
        self,
        v_spec: np.ndarray,
        o_spec: np.ndarray,
        rear_elig: np.ndarray | None = None,
        rear_prot: np.ndarray | None = None,
        vocal_rows: np.ndarray | None = None,
        *,
        mix_spec: np.ndarray | None = None,
        return_diag: bool = True,
    ) -> FrameReplayResult:
        if not self._ctx:
            raise RuntimeError('FrameReplaySession is closed')
        v_arr = np.ascontiguousarray(v_spec, dtype=np.complex64)
        o_arr = np.ascontiguousarray(o_spec, dtype=np.complex64)
        if v_arr.ndim != 3 or v_arr.shape[1:] != (2, BINS):
            raise ValueError(f'v_spec must have shape [T, 2, {BINS}], got {v_arr.shape}')
        if o_arr.shape != v_arr.shape:
            raise ValueError(f'o_spec shape {o_arr.shape} must match v_spec shape {v_arr.shape}')
        frames = int(v_arr.shape[0])
        if mix_spec is None:
            mix_arr = np.ascontiguousarray(v_arr + o_arr, dtype=np.complex64)
        else:
            mix_arr = np.ascontiguousarray(mix_spec, dtype=np.complex64)
            if mix_arr.shape != v_arr.shape:
                raise ValueError(f'mix_spec shape {mix_arr.shape} must match v_spec shape {v_arr.shape}')

        if frames == 0:
            empty = np.empty((0, 5, BINS), dtype=np.complex64)
            checks = compute_checks(v_arr, o_arr, mix_arr, empty, empty, empty)
            checks['capture_counts'] = {
                'scl_clip': 0,
                's_scl_clip': 0,
                'r_rat_clip': 0,
                'unmix_bins': 0,
                'side_keep_bins': 0,
            }
            diag = None
            if return_diag:
                diag = {
                    'scl': np.empty((0, BINS), np.float32),
                    's_scl': np.empty((0, BINS), np.float32),
                    'r_rat': np.empty((0, BINS), np.float32),
                    'w': np.empty((0, BINS), np.float32),
                    'g': np.empty((0, BINS), np.float32),
                    'cold_bin': np.empty((0, BINS), np.float32),
                    'anchor': np.empty((0, 3), np.float32),
                    'gate_g': np.empty((0,), np.float32),
                    'gate_g_used': np.empty((0,), np.float32),
                    'anchor_used': np.empty((0, 3), np.float32),
                    'gate_state': np.empty((0,), np.int32),
                    'voc_band': np.empty((0,), np.float32),
                    'e_dif': np.empty((0,), np.float32),
                    'e_sum': np.empty((0,), np.float32),
                    'centre_on': np.empty((0,), np.int32),
                    'scl_clip_count': np.empty((0,), np.int32),
                    's_scl_clip_count': np.empty((0,), np.int32),
                    'r_rat_clip_count': np.empty((0,), np.int32),
                    'unmix_bin_count': np.empty((0,), np.int32),
                    'side_keep_bin_count': np.empty((0,), np.int32),
                }
            return FrameReplayResult(empty, empty.copy(), empty.copy(), checks, diag)

        t0 = self.t_next
        controls = ((t0 + frames - 1) // 2) - (t0 // 2) + 1

        elig_arr = None
        if rear_elig is not None:
            elig_arr = np.ascontiguousarray(rear_elig, dtype=np.float32)
            if elig_arr.shape != (controls, 257):
                raise ValueError(f'rear_elig must have shape ({controls}, 257), got {elig_arr.shape}')
        prot_arr = None
        if rear_prot is not None:
            prot_arr = np.ascontiguousarray(rear_prot, dtype=np.float32)
            if prot_arr.shape != (controls, 257):
                raise ValueError(f'rear_prot must have shape ({controls}, 257), got {prot_arr.shape}')

        voc_arr = None
        voc_bins = 0
        if vocal_rows is not None:
            voc_arr = np.ascontiguousarray(vocal_rows, dtype=np.float32)
            if voc_arr.ndim != 3 or voc_arr.shape[0] != controls or voc_arr.shape[1] != 3 or voc_arr.shape[2] not in (129, 257):
                raise ValueError(
                    f'vocal_rows must have shape ({controls}, 3, 129|257), got {voc_arr.shape}'
                )
            voc_bins = int(voc_arr.shape[2])

        mix_out = np.empty((frames, 5, BINS), dtype=np.complex64)
        v_out = np.empty((frames, 5, BINS), dtype=np.complex64)
        o_out = np.empty((frames, 5, BINS), dtype=np.complex64)
        diag_vec = np.empty((frames, 6, BINS), dtype=np.float32) if return_diag else None
        diag_scalar = np.empty((frames, 18), dtype=np.float32)

        rc = self.lib.frame_replay_step(
            self._ctx,
            frames,
            v_arr.view(np.float32).ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
            o_arr.view(np.float32).ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
            mix_arr.view(np.float32).ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
            _as_f32_ptr(elig_arr),
            _as_f32_ptr(prot_arr),
            _as_f32_ptr(voc_arr),
            voc_bins,
            mix_out.view(np.float32).ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
            v_out.view(np.float32).ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
            o_out.view(np.float32).ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
            _as_f32_ptr(diag_vec),
            _as_f32_ptr(diag_scalar),
        )
        if rc != 0:
            raise RuntimeError(f'frame_replay_step failed with code {rc}')

        checks = compute_checks(v_arr, o_arr, mix_arr, mix_out, v_out, o_out)
        checks['capture_counts'] = {
            'scl_clip': int(np.sum(diag_scalar[:, 9])),
            's_scl_clip': int(np.sum(diag_scalar[:, 10])),
            'r_rat_clip': int(np.sum(diag_scalar[:, 11])),
            'unmix_bins': int(np.sum(diag_scalar[:, 12])),
            'side_keep_bins': int(np.sum(diag_scalar[:, 13])),
        }
        diag = None
        if return_diag:
            diag = {
                'scl': diag_vec[:, 0],
                's_scl': diag_vec[:, 1],
                'r_rat': diag_vec[:, 2],
                'w': diag_vec[:, 3],
                'g': diag_vec[:, 4],
                'cold_bin': diag_vec[:, 5],
                'anchor': diag_scalar[:, 0:3],
                'gate_g': diag_scalar[:, 3],
                'gate_g_used': diag_scalar[:, 14],
                'anchor_used': diag_scalar[:, 15:18],
                'gate_state': diag_scalar[:, 4].astype(np.int32),
                'voc_band': diag_scalar[:, 5],
                'e_dif': diag_scalar[:, 6],
                'e_sum': diag_scalar[:, 7],
                'centre_on': diag_scalar[:, 8].astype(np.int32),
                'scl_clip_count': diag_scalar[:, 9].astype(np.int32),
                's_scl_clip_count': diag_scalar[:, 10].astype(np.int32),
                'r_rat_clip_count': diag_scalar[:, 11].astype(np.int32),
                'unmix_bin_count': diag_scalar[:, 12].astype(np.int32),
                'side_keep_bin_count': diag_scalar[:, 13].astype(np.int32),
            }
        return FrameReplayResult(mix_out, v_out, o_out, checks, diag)


def run(
    lib,
    v_spec: np.ndarray,
    o_spec: np.ndarray,
    rear_elig: np.ndarray | None = None,
    rear_prot: np.ndarray | None = None,
    vocal_rows: np.ndarray | None = None,
    *,
    cfg: SceneConfig | None = None,
    cfg_overrides: dict | None = None,
    centre_frac: float = 1.0,
    vocal_attack_ms: float = 30.0,
    gate_on: bool = True,
    front_side_keep: float = 0.0,
    place_commit: float = 0.0,
    amb_uncold: float = 0.0,
    tx_scale: float = 1.0,
    centre_scale: float = 1.0,
    tx_top: np.ndarray | None = None,
    mix_spec: np.ndarray | None = None,
    return_diag: bool = True,
) -> FrameReplayResult:
    """Single-call convenience wrapper over FrameReplaySession."""
    with FrameReplaySession(
        lib,
        cfg=cfg,
        cfg_overrides=cfg_overrides,
        centre_frac=centre_frac,
        vocal_attack_ms=vocal_attack_ms,
        gate_on=gate_on,
        front_side_keep=front_side_keep,
        place_commit=place_commit,
        amb_uncold=amb_uncold,
        tx_scale=tx_scale,
        centre_scale=centre_scale,
        tx_top=tx_top,
    ) as sess:
        return sess.step(
            v_spec,
            o_spec,
            rear_elig,
            rear_prot,
            vocal_rows,
            mix_spec=mix_spec,
            return_diag=return_diag,
        )


def istft(spectrum: np.ndarray) -> np.ndarray:
    """Sine-window hop256 OLA; input frame0 starts at source sample -256."""
    spectrum = np.asarray(spectrum)
    frames = np.fft.irfft(spectrum, n=NFFT, axis=-1)
    window = np.sin(np.pi * (np.arange(NFFT) + 0.5) / NFFT)
    total = HOP * (len(frames) - 1) + NFFT
    signal = np.zeros((total, spectrum.shape[1]), dtype=np.float64)
    norm = np.zeros(total, dtype=np.float64)
    for i, frame in enumerate(frames):
        sl = slice(i * HOP, i * HOP + NFFT)
        signal[sl] += (frame * window).T
        norm[sl] += window ** 2
    signal /= np.maximum(norm[:, None], 1e-12)
    return signal[HOP:len(frames) * HOP]


if __name__ == '__main__':
    import argparse

    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--source', default=str(Path(__file__).resolve().parents[2] / 'hook/audio'))
    p.add_argument('--build', default=None)
    args = p.parse_args()
    lib = build(args.source, args.build)
    rng = np.random.default_rng(71)
    v = rng.normal(size=(40, 2, BINS, 2)).astype(np.float32).view(np.complex64)[..., 0]
    o = rng.normal(size=(40, 2, BINS, 2)).astype(np.float32).view(np.complex64)[..., 0]
    elig = rng.uniform(0, 1, (20, 257)).astype(np.float32)
    prot = (1.0 - elig).astype(np.float32)
    voc = rng.uniform(0, 1, (20, 3, 129)).astype(np.float32)
    voc[:, 2] = voc[:, :2].sum(1) + 0.4
    res = run(lib, v, o, elig, prot, voc)
    assert res.checks['finite'] and res.checks['rel_err_sources'] < 5e-7, res.checks
    print('OK', res.checks)
