/* native_height.h — dedicated 4-channel (L, R, Ls, Rs) native 5.1 -> 5.1.2 height extractor.
 *
 * Replaces the legacy 0.5*(L+Ls), 0.5*(R+Rs) fold into the stereo upmixer:
 *  - Analyses native front (L, R) and surround (Ls, Rs) pairs independently via two packed
 *    1024/256 sine-window RFFT pairs (no C/LFE input, no synthetic bed, no MaskNet, no rear carve).
 *  - Preserves authored surround ambience even when L == -Ls (destructive-cancellation guard b).
 *  - Matches stereo clear_512 latency (1024 + 512*lookahead frames), orthogonal phase tables,
 *    Haas pre-delay (180/156), 2-stage prime Schroeder all-pass dispersion, 960-sample (20 ms)
 *    raised-cosine live toggle ramp, and linked 9500/32768 (-10.75 dBFS) height rail guard.
 *  - Zero dynamic allocation, zero exported symbols, preallocated in the buffered render state.
 */
#ifndef SPA_NATIVE_HEIGHT_H
#define SPA_NATIVE_HEIGHT_H

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "scene_engine.h"
#include "stereo_upmix.h"

#define SPA_NH_PI          3.14159265358979323846f
#define SPA_NH_RAMP_FRAMES 960u
#define SPA_NH_GUARD_LIMIT (9500.0f / 32768.0f) /* -10.75 dBFS: matches kCabinHeightSampleLimit for J525 3D High (+6 dB) */

struct spa_native_height {
    /* Tables built once at init (off the realtime callback). */
    int initialized;
    uint32_t lookahead_frames;
    float window[SCENE_NFFT];
    float ht_b[SCENE_BINS];
    scene_cpx phHL[SCENE_BINS], phHR[SCENE_BINS];

    /* Per-stream state (cleared by spa_native_height_reset). */
    float sF[SCENE_BINS], fF[SCENE_BINS], cF[SCENE_BINS];
    float sS[SCENE_BINS], fS[SCENE_BINS], cS[SCENE_BINS];
    float in_f[SCENE_RING][2];
    float in_s[SCENE_RING][2];
    int in_head, in_count, next_frame;
    float ola_h[SCENE_RING][2];
    float hdline_l[SCENE_HEIGHT_DELAY_L], hdline_r[SCENE_HEIGHT_DELAY_R];
    float hap1_l[SCENE_HEIGHT_AP1_L], hap2_l[SCENE_HEIGHT_AP2_L];
    float hap1_r[SCENE_HEIGHT_AP1_R], hap2_r[SCENE_HEIGHT_AP2_R];
    int hdpos_l, hdpos_r, happos_l1, happos_l2, happos_r1, happos_r2;
    float look_f[SPA_SCENE_LOOKAHEAD_MAX * SCENE_MASK_HOP][2];
    float look_s[SPA_SCENE_LOOKAHEAD_MAX * SCENE_MASK_HOP][2];
    uint32_t look_pos;
    float fifo[SPA_SCENE_FIFO_FRAMES][2];
    uint32_t fifo_count;
    uint32_t ramp;
    float guard_held;

    /* Per-hop scratch (embedded in render state, never on callback stack). */
    scene_cpx XL[SCENE_BINS], XR[SCENE_BINS];
    scene_cpx XLs[SCENE_BINS], XRs[SCENE_BINS];
    scene_cpx htL[SCENE_BINS], htR[SCENE_BINS];
    float fft_scratch[8 * SCENE_NFFT];
};

static inline float spa_nh_bound(float x, float lim)
{
    if (!(x == x && x <= 1.0e20f && x >= -1.0e20f)) return 0.0f;
    return x > lim ? lim : (x < -lim ? -lim : x);
}

static inline float spa_nh_delay1(float *line, int *pos, int len, float x)
{
    const float y = line[*pos];
    line[*pos] = x;
    *pos = (*pos + 1 == len) ? 0 : (*pos + 1);
    return y;
}

static inline float spa_nh_allpass1(float *buf, int *pos, int len, float g, float x)
{
    const float d = buf[*pos];
    float w = x + g * d;
    const float y = d - g * w;
    if (w > -1.0e-20f && w < 1.0e-20f) w = 0.0f;
    buf[*pos] = spa_nh_bound(w, 4.0f);
    *pos = (*pos + 1 == len) ? 0 : (*pos + 1);
    return y;
}

static inline float spa_nh_ramp_gain(uint32_t ramp)
{
    if (ramp == 0u) return 0.0f;
    if (ramp >= SPA_NH_RAMP_FRAMES) return 1.0f;
    return 0.5f * (1.0f - cosf(SPA_NH_PI * (float)ramp * (1.0f / (float)SPA_NH_RAMP_FRAMES)));
}

static void spa_native_height_reset(struct spa_native_height *nh)
{
    if (!nh || !nh->initialized) return;
    memset(nh->sF, 0, sizeof(*nh) - offsetof(struct spa_native_height, sF));
    nh->in_head = SCENE_NFFT;
    nh->in_count = SCENE_NFFT;
    nh->next_frame = 0;
    nh->fifo_count = SPA_SCENE_LATENCY_FRAMES; /* primed with 1024 zeros -> exact D latency */
}

static void spa_native_height_init(struct spa_native_height *nh, uint32_t lookahead_controls)
{
    int k;
    if (!nh) return;
    memset(nh, 0, sizeof(*nh));
    if (lookahead_controls > SPA_SCENE_LOOKAHEAD_MAX)
        lookahead_controls = SPA_SCENE_LOOKAHEAD_MAX;
    nh->lookahead_frames = lookahead_controls * SCENE_MASK_HOP;
    for (k = 0; k < SCENE_NFFT; k++)
        nh->window[k] = sinf(SPA_NH_PI * ((float)k + 0.5f) / (float)SCENE_NFFT);
    for (k = 0; k < SCENE_BINS; k++) {
        const float hz = (float)k * (float)SCENE_SR / (float)SCENE_NFFT;
        nh->ht_b[k] = 0.65f * scene_smoothstep(hz, 850.0f, 1600.0f) *
                      (1.0f - 0.30f * scene_smoothstep(hz, 3000.0f, 8000.0f));
    }
    scene_phase_table(SCENE_BINS, 7u + 211u, +1.0f, nh->phHL);
    scene_phase_table(SCENE_BINS, 7u + 211u, -1.0f, nh->phHR);
    /* Prebuild FFT twiddle tables off the callback thread. */
    scene_rfft1024(nh->window, nh->XL, nh->fft_scratch);
    nh->initialized = 1;
    spa_native_height_reset(nh);
}

static void spa_native_height_window_pair(const float *ring, const float *win, int base,
                                          float *out_l, float *out_r)
{
    const int N = SCENE_NFFT, M = SCENE_RING - 1;
    int n;
    for (n = 0; n < N; n++) {
        const int idx = (base + n) & M;
        const float w = win[n];
        out_l[n] = ring[2 * idx + 0] * w;
        out_r[n] = ring[2 * idx + 1] * w;
    }
}

static void spa_native_height_frame(struct spa_native_height *nh, int t)
{
    const float eps = 1.0e-12f;
    const float a_s = 0.11665f;  /* ~43 ms at 256-sample hop */
    const float a_f = 0.48658f;  /* ~8 ms at 256-sample hop */
    const float ramp_m = (t + 1 >= SCENE_RAMP_HOPS) ? 1.0f : (float)(t + 1) / (float)SCENE_RAMP_HOPS;
    const int first = (t == 0);
    int k;

    for (k = 0; k < SCENE_BINS; k++) {
        const float flr = nh->XL[k].re,  fli = nh->XL[k].im;
        const float frr = nh->XR[k].re,  fri = nh->XR[k].im;
        const float slr = nh->XLs[k].re, sli = nh->XLs[k].im;
        const float srr = nh->XRs[k].re, sri = nh->XRs[k].im;
        const float eF = flr * flr + fli * fli + frr * frr + fri * fri;
        const float cFi = flr * frr + fli * fri; /* Re(conj(XL) * XR) */
        const float eS = slr * slr + sli * sli + srr * srr + sri * sri;
        const float cSi = slr * srr + sli * sri; /* Re(conj(XLs) * XRs) */
        float sF, fF, cF, sS, fS, cS, rF, rS, gF, gS;
        float alr, ali, arr, ari, flv_r, flv_i, frv_r, frv_i;
        float reAF, magA2, b, scl, srcLr, srcLi, srcRr, srcRi;
        const scene_cpx pL = nh->phHL[k], pR = nh->phHR[k];

        if (first) {
            sF = fF = eF; cF = cFi;
            sS = fS = eS; cS = cSi;
        } else {
            sF = nh->sF[k] + a_s * (eF - nh->sF[k]);
            fF = nh->fF[k] + a_f * (eF - nh->fF[k]);
            cF = nh->cF[k] + a_s * (cFi - nh->cF[k]);
            sS = nh->sS[k] + a_s * (eS - nh->sS[k]);
            fS = nh->fS[k] + a_f * (eS - nh->fS[k]);
            cS = nh->cS[k] + a_s * (cSi - nh->cS[k]);
        }
        nh->sF[k] = sF; nh->fF[k] = fF; nh->cF[k] = cF;
        nh->sS[k] = sS; nh->fS[k] = fS; nh->cS[k] = cS;

        rF = (sF + eps) / (fF + eps);
        if (rF > 1.0f) rF = 1.0f;
        gF = rF * (1.0f - scene_smoothstep(2.0f * cF / (sF + eps), 0.4f, 0.9f));

        rS = (sS + eps) / (fS + eps);
        if (rS > 1.0f) rS = 1.0f;
        gS = rS * (1.0f - scene_smoothstep(2.0f * cS / (sS + eps), 0.4f, 0.9f));

        alr = 0.56f * gS * slr; ali = 0.56f * gS * sli;
        arr = 0.56f * gS * srr; ari = 0.56f * gS * sri;
        flv_r = 0.32f * gF * flr; flv_i = 0.32f * gF * fli;
        frv_r = 0.32f * gF * frr; frv_i = 0.32f * gF * fri;

        /* Suppress destructively aligned front component so L == -Ls preserves surround ambience. */
        reAF = (alr * flv_r + ali * flv_i) + (arr * frv_r + ari * frv_i);
        magA2 = (alr * alr + ali * ali) + (arr * arr + ari * ari);
        b = 1.0f - scene_smoothstep(-reAF / (magA2 + eps), 0.15f, 0.50f);

        b *= 0.5f; /* Trim front only after the cancellation test. */
        scl = nh->ht_b[k] * ramp_m;
        srcLr = (alr + b * flv_r) * scl;
        srcLi = (ali + b * flv_i) * scl;
        srcRr = (arr + b * frv_r) * scl;
        srcRi = (ari + b * frv_i) * scl;

        nh->htL[k].re = srcLr * pL.re - srcLi * pL.im;
        nh->htL[k].im = srcLr * pL.im + srcLi * pL.re;
        nh->htR[k].re = srcRr * pR.re - srcRi * pR.im;
        nh->htR[k].im = srcRr * pR.im + srcRi * pR.re;
    }
}

static void spa_native_height_process_chunk_f32(struct spa_native_height *nh,
                                                const float *src_declared, unsigned src_stride,
                                                size_t frames, const float *aligned_gain,
                                                int want_height, float *out8)
{
    const int N = SCENE_NFFT, H = SCENE_HOP, M = SCENE_RING - 1;
    const float kRelease = 1.0f - 1.0f / 7200.0f;
    size_t f, pop;

    /* 1. Push (L,R) and (Ls,Rs) through optional lookahead ring into the 1024/256 STFT ring. */
    for (f = 0; f < frames; f++) {
        const float *s = src_declared + f * src_stride;
        float fl = spa_nh_bound(s[0], 4.0f);
        float fr = spa_nh_bound(s[1], 4.0f);
        float sl = spa_nh_bound(s[4], 4.0f);
        float sr = spa_nh_bound(s[5], 4.0f);
        int idx;

        if (nh->lookahead_frames > 0u) {
            const uint32_t lp = nh->look_pos;
            const float dl = nh->look_f[lp][0], dr = nh->look_f[lp][1];
            const float dsl = nh->look_s[lp][0], dsr = nh->look_s[lp][1];
            nh->look_f[lp][0] = fl; nh->look_f[lp][1] = fr;
            nh->look_s[lp][0] = sl; nh->look_s[lp][1] = sr;
            if (++nh->look_pos >= nh->lookahead_frames) nh->look_pos = 0u;
            fl = dl; fr = dr; sl = dsl; sr = dsr;
        }
        idx = nh->in_head;
        nh->in_f[idx][0] = fl; nh->in_f[idx][1] = fr;
        nh->in_s[idx][0] = sl; nh->in_s[idx][1] = sr;
        nh->in_head = (nh->in_head + 1) & M;
        nh->in_count++;

        while (nh->in_count >= N) {
            const int t = nh->next_frame;
            const int base = (nh->in_head - nh->in_count) & M;
            float *in_l = nh->fft_scratch + 2 * N;
            float *in_r = nh->fft_scratch + 3 * N;
            float *hl_t = nh->fft_scratch + 4 * N;
            float *hr_t = nh->fft_scratch + 5 * N;
            int n;

            spa_native_height_window_pair(&nh->in_f[0][0], nh->window, base, in_l, in_r);
            scene_rfft1024_pair(in_l, in_r, nh->XL, nh->XR, nh->fft_scratch);
            spa_native_height_window_pair(&nh->in_s[0][0], nh->window, base, in_l, in_r);
            scene_rfft1024_pair(in_l, in_r, nh->XLs, nh->XRs, nh->fft_scratch);

            spa_native_height_frame(nh, t);
            scene_irfft1024_pair(nh->htL, nh->htR, hl_t, hr_t, nh->fft_scratch);

            for (n = 0; n < N; n++) {
                const int oidx = (base + n) & M;
                const float w = nh->window[n];
                nh->ola_h[oidx][0] += hl_t[n] * w;
                nh->ola_h[oidx][1] += hr_t[n] * w;
            }
            for (n = 0; n < H; n++) {
                const int oidx = (base + n) & M;
                if (t >= N / H) {
                    float hl = spa_nh_delay1(nh->hdline_l, &nh->hdpos_l, SCENE_HEIGHT_DELAY_L,
                                             nh->ola_h[oidx][0] * 0.5f);
                    hl = spa_nh_allpass1(nh->hap1_l, &nh->happos_l1, SCENE_HEIGHT_AP1_L,  0.58f, hl);
                    hl = spa_nh_allpass1(nh->hap2_l, &nh->happos_l2, SCENE_HEIGHT_AP2_L, -0.52f, hl);
                    float hr = spa_nh_delay1(nh->hdline_r, &nh->hdpos_r, SCENE_HEIGHT_DELAY_R,
                                             nh->ola_h[oidx][1] * 0.5f);
                    hr = spa_nh_allpass1(nh->hap1_r, &nh->happos_r1, SCENE_HEIGHT_AP1_R, -0.58f, hr);
                    hr = spa_nh_allpass1(nh->hap2_r, &nh->happos_r2, SCENE_HEIGHT_AP2_R,  0.52f, hr);
                    if (nh->fifo_count < SPA_SCENE_FIFO_FRAMES) {
                        nh->fifo[nh->fifo_count][0] = hl;
                        nh->fifo[nh->fifo_count][1] = hr;
                        nh->fifo_count++;
                    }
                }
                nh->ola_h[oidx][0] = 0.0f;
                nh->ola_h[oidx][1] = 0.0f;
            }
            if (nh->next_frame < SCENE_RAMP_HOPS + 16)
                nh->next_frame++;
            nh->in_count -= H;
        }
    }

    /* 2. Pop aligned samples, apply SoundCheck gain + 20 ms cosine ramp + linked -10.75 dBFS rail. */
    pop = nh->fifo_count < frames ? nh->fifo_count : frames;
    for (f = 0; f < frames; f++) {
        float hl = 0.0f, hr = 0.0f;
        const float g_prog = aligned_gain ? spa_nh_bound(aligned_gain[f], 1.0e6f) : 1.0f;
        float w, keep, peak;

        if (want_height) {
            if (nh->ramp < SPA_NH_RAMP_FRAMES) nh->ramp++;
        } else {
            if (nh->ramp > 0u) nh->ramp--;
        }
        w = spa_nh_ramp_gain(nh->ramp);
        if (f < pop && w > 0.0f) {
            hl = nh->fifo[f][0] * w * g_prog;
            hr = nh->fifo[f][1] * w * g_prog;
        }
        keep = 1.0f - nh->guard_held;
        hl *= keep;
        hr *= keep;
        nh->guard_held *= kRelease;
        if (nh->guard_held < 1.0e-5f) nh->guard_held = 0.0f;
        peak = fabsf(hl) > fabsf(hr) ? fabsf(hl) : fabsf(hr);
        if (peak > SPA_NH_GUARD_LIMIT) {
            const float g = (SPA_NH_GUARD_LIMIT - 4.0f / 32768.0f) / peak;
            hl *= g;
            hr *= g;
            nh->guard_held = 1.0f - (1.0f - nh->guard_held) * g;
        }
        out8[f * SPA_STEREO_UPMIX_MAX_OUTPUT_CHANNELS + 6] = hl;
        out8[f * SPA_STEREO_UPMIX_MAX_OUTPUT_CHANNELS + 7] = hr;
    }
    nh->fifo_count -= (uint32_t)pop;
    if (nh->fifo_count > 0u) {
        memmove(nh->fifo, nh->fifo + pop, nh->fifo_count * sizeof(nh->fifo[0]));
    }
}

/* Process `frames` of declared-order 5.1/5.1.2 F32 input (L=0, R=1, Ls=4, Rs=5), writing
 * time-aligned (TFL, TFR) into out8[f*8 + 6..7] with `aligned_gain[f]` (already delayed by D)
 * and smooth 20 ms raised-cosine live toggle controlled by `want_height`.
 * Internally chunks to <= 512 frames so any caller block size fits within fifo[2048]. */
static void spa_native_height_process_f32(struct spa_native_height *nh,
                                          const float *src_declared, unsigned src_stride,
                                          size_t frames, const float *aligned_gain,
                                          int want_height, float *out8)
{
    size_t done = 0u;
    if (!nh || !nh->initialized || !src_declared || !out8 || frames == 0u) return;
    while (done < frames) {
        size_t chunk = frames - done;
        if (chunk > 512u) chunk = 512u;
        spa_native_height_process_chunk_f32(
            nh,
            src_declared + done * src_stride, src_stride,
            chunk,
            aligned_gain ? aligned_gain + done : NULL,
            want_height,
            out8 + done * SPA_STEREO_UPMIX_MAX_OUTPUT_CHANNELS);
        done += chunk;
    }
}

#endif /* SPA_NATIVE_HEIGHT_H */
