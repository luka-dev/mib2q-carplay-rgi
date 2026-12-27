/*
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */

#include "stereo_upmix.h"

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define SPA_UPMIX_HAVE_NEON 1
#else
#define SPA_UPMIX_HAVE_NEON 0
#endif

#include <float.h>
#include <limits.h>
#include <math.h>
#include <string.h>

#define SPA_STEREO_UPMIX_MAGIC UINT32_C(0x5355504d) /* "SUPM" */

#ifdef SPA_STEREO_UPMIX_TESTING
void (*spa_stereo_upmix_test_scene_mask_observer)(uint64_t pushed, const float *elig,
                                                  const float *prot) = NULL;
#endif

/* LFE assist and front-door woofer relief at 48 kHz.
 *
 * The amplifier already sends 0.40 (L + R) to its sub bus and low-passes that
 * bus itself (66 Hz), so the LFE channel is a level assist to that feed and
 * only helps where it is in phase with it.
 *  - kDoorReliefBp (42-66 Hz band-pass, Q 2.25) times kDoorReliefCut is taken
 *    out of front L/R: -2.4 dB at 50-54 Hz, -1.9 at 63, -1.4 at 72, under
 *    0.6 dB from 100 Hz up.  The band is the sub's own -3 dB passband (33.6-
 *    63.4 Hz, -14.5 dB at 100 Hz, J525 R211 per the RE review): what leaves
 *    the doors is what the sub can play, and the in-phase assist (below)
 *    reinforces exactly there.  An earlier 72 Hz Q 0.85 band-pass removed
 *    up to -2.5 dB out to 125 Hz (-1.3 dB at 160) - 80-160 Hz, which the sub
 *    does not play, left only the door woofers, and the gate measured
 *    `spk total 80-160` -3.1 dB against plain stereo on bass-heavy masters
 *    (round 3, 2026-11-14).  The relief stays a pure per-channel cut: the
 *    door woofers never get more 50-90 Hz than plain stereo (TSB 2052251/4).
 *  - kLfeLow twice = a 65 Hz LR4 low-pass (-14 dB at 96 Hz against 40 Hz).  A
 *    low-pass that steep lags by 7 ms, so it does not run on the front: it
 *    runs on the input kLfeLookahead frames ahead of it, which the scene's own
 *    latency already holds (the dry ring).  That leaves the LFE within 7 deg
 *    of the front from 30 to 80 Hz (host probe, mono sine).
 * On the sub bus (amp model, mono input, against plain stereo) that is
 * +3.8 dB at 25 Hz, +3.6 at 31, +3.1 at 40, +2.1 at 50, +0.7 at 63 (the old
 * wide relief also took the amp's own feed down there), then above 80 Hz it
 * rides the smaller removal: -0.7 dB at 80, -1.1 at 100, -1.2 at 125.
 *
 * Until 2026-11-11 the low-pass (34 Hz) was cascaded on the band-pass, on the
 * front, and the cut was 0.46.  That was in phase with the front at 30 Hz only
 * (-84 deg at 50 Hz, -153 at 72), so above 45 Hz it cancelled the amplifier's
 * own feed: -1.2 dB at 50 Hz and -10 dB at 72 on the sub bus, with the doors
 * another -5.7 dB down there -- a hole from 55 to 100 Hz against plain stereo. */
static const struct spa_upmix_biquad_coefficients kDoorReliefBp = {
    1.56833408328098433e-03f,
    0.0f,
    -1.56833408328098433e-03f,
    -1.99681590900286254f,
    9.96863331833437893e-01f
};
static const struct spa_upmix_biquad_coefficients kLfeLow = {   /* Butterworth, 65 Hz */
    1.79902141421212197e-05f,
    3.59804282842424394e-05f,
    1.79902141421212197e-05f,
    -1.98796733592390140e+00f,
    9.88039296780469978e-01f
};
#define SPA_UPMIX_LFE_LOOKAHEAD 250u   /* frames (5.21 ms); balances sub-bus & 55-80 Hz door-woofer phase */
static const float kDoorReliefCut = 0.25f;
static const float kLfeKickAccent = 0.40f;   /* +3.3 dB over the 0.96 rest gain */
/* Rear dynamics and the kick accent at the NORMAL level, as a share of scene_dynamics
 * (INTENSE runs the swell, the tail and the accent at all of it, and no attack hold). */
static const float kDynNormalShare = 0.5f;
static const float kCabinSampleLimit = 32275.0f; /* 0.985 FS + rounding margin */

/* J525 profile-0/bank-1 cabin-guard matrix, input-major [6][8] (inputs L, R,
 * C, LFE, Ls, Rs x buses 0..7), shared by the S16, S32 and float guards.
 * The -99 dB floor stands in for "this channel does not feed this bus"; it is
 * small enough that a floor LFE entry can never bound an S16 LFE sample.
 *
 * kInputMatrix: speaker-circuit weights at
 * unity DSP volume gain (raw_vol=108, Bank 2, Row 1) normalized to 0.985 FS
 * against C4ED3 limiter thresholds T2 (0.985 * |H_c| / T2):
 *  - bus 0,1 (cfg00/01 front mid/A-pillar, T2=0.89): 200-4500 Hz passband-RMS
 *    0.8360 L/R + 0.5270 C (7.9 kHz +5.5 dB shelf is C=0 and identical to OFF).
 *  - bus 2 (cfg10 centre mid R208, T2=0.89): peak bound @ 3.99 kHz,
 *    0.4040 (L + R) + 0.7180 C (dominates cfg11 tweeter where C != 0).
 *  - bus 3 (MOST LFE slot rail): 1.0000 LFE; physical <65 Hz sub excursion on
 *    cfg14/15 R211 is bounded separately from _lfe_bus_lr (low48_l + low48_r).
 *  - bus 4,5 (cfg08/09 rear doors, C4B4F=+4 dB, T2=0.81): 250-4500 Hz
 *    passband-RMS 0.4750 L/R + 1.3390 Ls/Rs (narrow Q>3 482 Hz bump is 2.02x,
 *    +3.57 dB re T2, absorbed cleanly by J525's per-channel C4ED3 limiter).
 *  - bus 6,7 (cfg07/06 C-pillar effects, C4B4F=-6 dB, T2=0.95): peak bound @
 *    922 Hz, 0.3190 L/R + 1.2680 Ls/Rs.
 *
 * It replaced the raw pre-C4B4F input-mixer bound (0xA903C/0x126A07): that
 * matrix treated the rear buses as 6-9 dB hotter than the speakers are. */
static const float kCabinTrueMaxColumnNorm = 1.82f;
static const float kCabinClearMaxColumnNorm = 1.34f;
/* Height TFL/TFR rail ceiling (0.290 FS = -10.75 dBFS): empirically keeps all 23 mastered
 * corpus tracks <= -3.0 dBFS (0 clips) at MMI 3D = High (+6 dB) through J525 A-pillar R220
 * crossover/EQ filters while staying transparent on diffuse pads and -16 dBFS music. */
static const float kCabinHeightSampleLimit = 9500.0f;
#define CABIN_FLOOR 0.00001122018454f
static const float kInputMatrix[6][8] = {
    {0.8360f, CABIN_FLOOR, 0.4040f, CABIN_FLOOR, 0.4750f, CABIN_FLOOR, 0.3190f, CABIN_FLOOR},
    {CABIN_FLOOR, 0.8360f, 0.4040f, CABIN_FLOOR, CABIN_FLOOR, 0.4750f, CABIN_FLOOR, 0.3190f},
    {0.5270f, 0.5270f, 0.7180f, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR},
    {CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, 1.0000f, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR},
    {CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, 1.3390f, CABIN_FLOOR, 1.2680f, CABIN_FLOOR},
    {CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, 1.3390f, CABIN_FLOOR, 1.2680f}
};
/* Patched J525 5.1.2 Cave 2 matrix: Bus_L/R/C diagonal, Bus_Ls/Rs/7/8 free of front L/R bleed,
 * Bus_LFE hardware crossover preserved (bounded separately via lfe_sub_lr). */
static const float kInputMatrixClear[6][8] = {
    {0.8360f, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR},
    {CABIN_FLOOR, 0.8360f, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR},
    {CABIN_FLOOR, CABIN_FLOOR, 0.7180f, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR},
    {CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, 1.0000f, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR},
    {CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, 1.3390f, CABIN_FLOOR, 1.2680f, CABIN_FLOOR},
    {CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, CABIN_FLOOR, 1.3390f, CABIN_FLOOR, 1.2680f}
};
#undef CABIN_FLOOR

const float *spa_stereo_upmix_input_matrix(void)
{
    return &kInputMatrix[0][0];
}

static float spa_upmix_absf(float value)
{
    return value < 0.0f ? -value : value;
}

static float spa_upmix_bound(float value, float limit)
{
    if (value > limit) return limit;
    if (value < -limit) return -limit;
    return value;
}

static float spa_upmix_smoothstep(float value, float low, float high)
{
    float normalized;

    if (value <= low) return 0.0f;
    if (value >= high) return 1.0f;
    normalized = (value - low) / (high - low);
    return normalized * normalized * (3.0f - 2.0f * normalized);
}

static int16_t spa_upmix_float_to_s16(float value)
{
    long rounded = lrintf(spa_upmix_bound(value, 32767.0f));
    if (rounded < -32768L) rounded = -32768L;
    return (int16_t)rounded;
}

static int32_t spa_upmix_double_to_s32(double scaled)
{
    if (!(scaled == scaled)) return 0;
    scaled += (scaled >= 0.0) ? 0.5 : -0.5;
    if (scaled >= 2147483647.0) return INT32_MAX;
    if (scaled <= -2147483648.0) return INT32_MIN;
    return (int32_t)scaled;
}

static int32_t spa_upmix_float_to_s32(float value)
{
    return spa_upmix_double_to_s32((double)value * 65536.0);
}

/* Eight of these run per output frame and the body is a dozen operations, so
 * the call overhead was most of the cost; GCC leaves it out of line because
 * the caller is already large.  Same arithmetic, same order, same result. */
#if defined(__GNUC__)
__attribute__((always_inline, unused))
#endif
static inline float spa_upmix_biquad(
    float input, float state[2],
    const struct spa_upmix_biquad_coefficients *coefficients)
{
    float output = coefficients->b0 * input + state[0];
    float next_z1;
    float next_z2;

    output = spa_upmix_bound(output, 4.0f);
    next_z1 = coefficients->b1 * input - coefficients->a1 * output +
              state[1];
    next_z2 = coefficients->b2 * input - coefficients->a2 * output;
    if (next_z1 > -1.0e-20f && next_z1 < 1.0e-20f) next_z1 = 0.0f;
    if (next_z2 > -1.0e-20f && next_z2 < 1.0e-20f) next_z2 = 0.0f;
    state[0] = spa_upmix_bound(next_z1, 4.0f);
    state[1] = spa_upmix_bound(next_z2, 4.0f);
    return output;
}

#if SPA_UPMIX_HAVE_NEON
/* spa_upmix_biquad for the L/R pair, one channel per lane: every lane does the
 * scalar operations in the scalar order, and the two states are independent.
 * The one NEON difference is denormal flushing, which the 1e-20 state flush
 * already applies to the state, and a denormal output is 0 in S16 either way. */
static inline float32x2_t spa_upmix_biquad_pair(
    float32x2_t input, float state_l[2], float state_r[2],
    const struct spa_upmix_biquad_coefficients *c)
{
    const float32x2_t limit = vdup_n_f32(4.0f);
    const float32x2_t negative_limit = vdup_n_f32(-4.0f);
    const float32x2_t tiny = vdup_n_f32(1.0e-20f);
    const float32x2_t zero = vdup_n_f32(0.0f);
    float32x2x2_t z = vtrn_f32(vld1_f32(state_l), vld1_f32(state_r));
    float32x2_t output = vadd_f32(vmul_n_f32(input, c->b0), z.val[0]);
    float32x2_t next_z1;
    float32x2_t next_z2;

    output = vmin_f32(vmax_f32(output, negative_limit), limit);
    next_z1 = vadd_f32(vsub_f32(vmul_n_f32(input, c->b1),
                                vmul_n_f32(output, c->a1)), z.val[1]);
    next_z2 = vsub_f32(vmul_n_f32(input, c->b2), vmul_n_f32(output, c->a2));
    next_z1 = vbsl_f32(vcalt_f32(next_z1, tiny), zero, next_z1);
    next_z2 = vbsl_f32(vcalt_f32(next_z2, tiny), zero, next_z2);
    z = vtrn_f32(vmin_f32(vmax_f32(next_z1, negative_limit), limit),
                 vmin_f32(vmax_f32(next_z2, negative_limit), limit));
    vst1_f32(state_l, z.val[0]);
    vst1_f32(state_r, z.val[1]);
    return output;
}

static inline float32x2_t spa_upmix_pair(float l, float r)
{
    return vset_lane_f32(r, vdup_n_f32(l), 1);
}
#endif

/* ahead_l/r: the input SPA_UPMIX_LFE_LOOKAHEAD frames ahead of render_l/r. */
static float spa_upmix_lfe_normalized(
    struct spa_stereo_upmix *state, float *render_l, float *render_r,
    float lfe_in_l, float lfe_in_r,
    float bass_confidence, float drum_confidence)
{
    const float normalized_l = *render_l * (1.0f / 32768.0f);
    const float normalized_r = *render_r * (1.0f / 32768.0f);
#if SPA_UPMIX_HAVE_NEON
    float32x2_t door = spa_upmix_biquad_pair(
        spa_upmix_pair(normalized_l, normalized_r),
        state->_runtime._lfe_low48_state[0][0],
        state->_runtime._lfe_low48_state[1][0], &kDoorReliefBp);
    float32x2_t low48 = spa_upmix_biquad_pair(
        spa_upmix_biquad_pair(
            spa_upmix_pair(lfe_in_l, lfe_in_r),
            state->_runtime._lfe_low48_state[0][1],
            state->_runtime._lfe_low48_state[1][1], &kLfeLow),
        state->_runtime._lfe_low48_state[0][2],
        state->_runtime._lfe_low48_state[1][2], &kLfeLow);
    float door_l = vget_lane_f32(door, 0);
    float door_r = vget_lane_f32(door, 1);
    float low48_l = vget_lane_f32(low48, 0);
    float low48_r = vget_lane_f32(low48, 1);
#else
    float door_l = spa_upmix_biquad(
        normalized_l, state->_runtime._lfe_low48_state[0][0], &kDoorReliefBp);
    float door_r = spa_upmix_biquad(
        normalized_r, state->_runtime._lfe_low48_state[1][0], &kDoorReliefBp);
    float low48_l = spa_upmix_biquad(
        spa_upmix_biquad(lfe_in_l, state->_runtime._lfe_low48_state[0][1], &kLfeLow),
        state->_runtime._lfe_low48_state[0][2], &kLfeLow);
    float low48_r = spa_upmix_biquad(
        spa_upmix_biquad(lfe_in_r, state->_runtime._lfe_low48_state[1][1], &kLfeLow),
        state->_runtime._lfe_low48_state[1][2], &kLfeLow);
#endif
    *render_l = (normalized_l - kDoorReliefCut * door_l) * 32768.0f;
    *render_r = (normalized_r - kDoorReliefCut * door_r) * 32768.0f;
    state->_runtime._lfe_bus_lr = (low48_l + low48_r) * 32768.0f;
    const float power_alpha = 0.00075f;
    float target_polarity;
    float polarity_alpha;
    float normalization;
    float sub_band;
    float magnitude;
    float transient_ratio;
    float transient;
    float target_gain;
    float kick;
    float gain_alpha;

    state->_runtime._lfe_power_l += power_alpha *
        (low48_l * low48_l - state->_runtime._lfe_power_l);
    state->_runtime._lfe_power_r += power_alpha *
        (low48_r * low48_r - state->_runtime._lfe_power_r);
    state->_runtime._lfe_cross += power_alpha *
        (low48_l * low48_r - state->_runtime._lfe_cross);
    /* Preserve coherent anti-phase bass instead of cancelling it in a mono
     * sum. Correlation is a slow control signal, so its square root runs at
     * 1.5 kHz while the continuous polarity move remains sample-rate. */
    if ((state->_runtime._lfe_correlation_tick++ & 31u) == 0u) {
        float denominator = sqrtf(state->_runtime._lfe_power_l *
            state->_runtime._lfe_power_r + 1.0e-20f);
        float correlation = denominator > 1.0e-10f
            ? state->_runtime._lfe_cross / denominator : 1.0f;
        float anti_phase;

        correlation = spa_upmix_bound(correlation, 1.0f);
        anti_phase = spa_upmix_smoothstep(
            -correlation, 0.20f, 0.75f);
        state->_runtime._lfe_target_polarity = 1.0f - 2.0f * anti_phase;
    }
    target_polarity = state->_runtime._lfe_target_polarity;
    polarity_alpha = target_polarity < state->_runtime._lfe_polarity
        ? 0.0018f : 0.00045f;
    state->_runtime._lfe_polarity += polarity_alpha *
        (target_polarity - state->_runtime._lfe_polarity);
    normalization = 0.70710678118654752440f -
        0.20710678118654752440f *
        spa_upmix_absf(state->_runtime._lfe_polarity);
    sub_band = normalization * (low48_l +
        state->_runtime._lfe_polarity * low48_r);

    magnitude = fabsf(low48_l) > fabsf(low48_r)
        ? fabsf(low48_l) : fabsf(low48_r);
    state->_runtime._lfe_fast_envelope +=
        (magnitude > state->_runtime._lfe_fast_envelope ? 0.080f : 0.003f) *
        (magnitude - state->_runtime._lfe_fast_envelope);
    state->_runtime._lfe_slow_envelope +=
        (magnitude > state->_runtime._lfe_slow_envelope ? 0.0010f : 0.0002f) *
        (magnitude - state->_runtime._lfe_slow_envelope);
    transient_ratio = state->_runtime._lfe_fast_envelope /
        (state->_runtime._lfe_slow_envelope + 1.0e-8f);
    transient = spa_upmix_smoothstep(transient_ratio, 1.15f, 2.20f);
    bass_confidence = spa_upmix_bound(bass_confidence, 1.0f);
    if (bass_confidence < 0.0f) bass_confidence = 0.0f;
    drum_confidence = spa_upmix_bound(drum_confidence, 1.0f);
    if (drum_confidence < 0.0f) drum_confidence = 0.0f;
    /* The kick, not the bass line: a low transient the net calls drums gets up
     * to +3 dB for the hit (5 ms up, 40 ms back), a sustained bass note none. */
    kick = state->_tune[7] * kLfeKickAccent * transient *
        spa_upmix_smoothstep(drum_confidence, 0.25f, 0.50f);   /* the posterior idles near 0.27 */
    target_gain = 0.96f + 0.08f * bass_confidence +
        0.08f * drum_confidence + 0.08f * transient;
    if (target_gain > 1.10f) target_gain = 1.10f;
    target_gain += kick;
    gain_alpha = target_gain > state->_runtime._lfe_dynamic_gain
        ? 0.0040f : 0.0005f;
    state->_runtime._lfe_dynamic_gain += gain_alpha *
        (target_gain - state->_runtime._lfe_dynamic_gain);

    return sub_band * state->_runtime._lfe_dynamic_gain;
}

/* Release of the held guard reduction, per frame: ~150 ms to 1/e at 48 kHz. */
static const float kCabinGuardRelease = 1.0f / 7200.0f;
/* Share of a rear-bus overload that the rears alone give up.  All of it: the
 * rear made the overload, and the front (the lead, the stage) must not be
 * turned down for it.  What that used to cost, a scene that sank on loud
 * masters while the front kept its hole, is now the rear trim's business. */
static const float kCabinRearShare = 1.0f;
/* Power-preserving phantom-centre spillover (C -> L + R): when the sqrt(2)
 * centre vocal exceeds the channel/bus rail without SoundCheck headroom, spill
 * the excess symmetrically back into L and R at 1/sqrt(2) with the same held
 * release so the vocal stays centred and unclipped without linked mix ducking. */
static const float kCabinCentreSpillGain = 0.70710678f;
static const float kCabinMaxCentreSpill = 0.40f;

static inline float spa_upmix_guard_q(float value, int quantize_s16)
{
    return quantize_s16 ? truncf(value) : value;
}

/* `held` (may be NULL = the stateless per-sample guard the tests exercise) is
 * the reduction carried between frames: [0] linked (all six channels), [1] the
 * rears alone, [2] phantom-centre spillover (C -> L + R), [3] what centre bus 2
 * (0.404 (L+R) + 0.718 C) itself still asks of the linked events - the
 * reduction that would bring it under the limit after the spill gave what it
 * had, whether or not it was the event's loudest bus (on a loud master the
 * front rails overflow alongside it, and the argmax alone hid the centre's
 * share; the corpus measured the move adding +0.4..1.0 dB to the linked depth
 * that way) - released with [0] but never applied here, the centre trim in
 * spa_scene_process takes it back at the cause; [4] the bus that bound the
 * last linked event (0-7; 8 = a channel rail, 9 = the sub excursion).  Without
 * it the gain was recomputed from every frame's own
 * peak, i.e. it followed the waveform: on loud hard-panned or wide material --
 * exactly when the +6/+9 dB rear rows overflow a bus -- that is a clipper, not
 * a limiter (a hard-left 1 kHz sine at 0 dBFS came out with 22 % THD on the
 * front and the rear, and a centred voice was gain-modulated by a panned
 * instrument).  With it the reduction a peak needed is kept and released
 * slowly, so the next cycles pass through a near-constant gain.
 *
 * Order of repair: phantom-centre spillover, the LFE, then the rears alone,
 * then everything.  The buses that overflow on music are the rear ones
 * (bus = 0.71 front + 2.0 or 2.8 rear); a bus the fronts and the centre fill
 * by themselves is left to spillover + the linked stage.  Taking the
 * whole mix down for them made the guard a limiter on the front stage of every
 * loud master (-1.5 dB mean, 79 % of the time on a -11.5 dBFS RMS clip).  The
 * linked stage stays as the rail guarantee for whatever spillover and the
 * rears cannot fix. */
/* The samples are S16-scaled floats that may still be over full scale (the
 * power-preserving centre and the rear dynamics add up to +3..4.5 dB): rounding
 * them to S16 before this point was a hard clip the held reduction never saw.
 * `quantize_s16` truncates intermediate guard steps for S16 callers while S32
 * callers keep continuous 24-bit precision down to the final S32 store. */
static void spa_upmix_height_guard(float h[2], float *held_h, int quantize_s16)
{
    float peak;
    if (held_h && *held_h > 0.0f) {
        float reduction = *held_h;
        const float gain = 1.0f - reduction;
        h[0] = spa_upmix_guard_q(h[0] * gain, quantize_s16);
        h[1] = spa_upmix_guard_q(h[1] * gain, quantize_s16);
        reduction -= reduction * kCabinGuardRelease;
        *held_h = reduction < 1.0e-5f ? 0.0f : reduction;
    }
    peak = spa_upmix_absf(h[0]);
    if (spa_upmix_absf(h[1]) > peak) peak = spa_upmix_absf(h[1]);
    if (peak > kCabinHeightSampleLimit) {
        const float gain = (kCabinHeightSampleLimit - 4.0f) / peak;
        h[0] = spa_upmix_guard_q(h[0] * gain, quantize_s16);
        h[1] = spa_upmix_guard_q(h[1] * gain, quantize_s16);
        if (held_h) *held_h = 1.0f - (1.0f - *held_h) * gain;
    }
}

static void spa_upmix_cabin_guard(float sample[6], int adjust_lfe,
                                  float lfe_sub_lr, float *held, int quantize_s16,
                                  int clean_matrix)
{
    const float (*const m)[8] = clean_matrix ? kInputMatrixClear : kInputMatrix;
    const float max_col_norm = clean_matrix ? kCabinClearMaxColumnNorm : kCabinTrueMaxColumnNorm;
    float front[8], rear[8];
    unsigned bus, ch;
    int bind;
    float peak = 0.0f, rear_gain = 1.0f, s_applied = 0.0f;

    if (held && held[2] > 0.0f) {
        float s = held[2];
        const float c = sample[2];
        const float spill = kCabinCentreSpillGain * s * c;

        s_applied = s;
        sample[0] = spa_upmix_guard_q(sample[0] + spill, quantize_s16);
        sample[1] = spa_upmix_guard_q(sample[1] + spill, quantize_s16);
        sample[2] = spa_upmix_guard_q(c * (1.0f - s), quantize_s16);
        s -= s * kCabinGuardRelease;
        held[2] = s < 1.0e-5f ? 0.0f : s;
    }
    if (held && held[0] > 0.0f) {
        float reduction = held[0];
        const float gain = 1.0f - reduction;

        for (ch = 0; ch < 6; ++ch)
            sample[ch] = spa_upmix_guard_q(sample[ch] * gain, quantize_s16);
        lfe_sub_lr *= gain;
        reduction -= reduction * kCabinGuardRelease;
        held[0] = reduction < 1.0e-5f ? 0.0f : reduction;
    }
    if (held && held[1] > 0.0f) {
        float reduction = held[1];
        const float gain = 1.0f - reduction;

        sample[4] = spa_upmix_guard_q(sample[4] * gain, quantize_s16);
        sample[5] = spa_upmix_guard_q(sample[5] * gain, quantize_s16);
        reduction -= reduction * kCabinGuardRelease;
        held[1] = reduction < 1.0e-5f ? 0.0f : reduction;
    }
    if (held && held[3] > 0.0f) {          /* telemetry only: released with [0], applied by the centre trim */
        float reduction = held[3];

        reduction -= reduction * kCabinGuardRelease;
        held[3] = reduction < 1.0e-5f ? 0.0f : reduction;
    }

    /* Nothing here can bind while every bus row stays below the limit, and
     * |bus value| <= max column sum * max |sample|.  This is the per-frame hot
     * spot of the whole renderer, so leave before touching the matrix at all.
     * Exactly equivalent: the bound also covers the channel peaks, which are
     * then all below the limit too (plus the <65 Hz sub excursion in TRUE). */
    for (ch = 0; ch < 6; ++ch)
        if (spa_upmix_absf((float)sample[ch]) > peak)
            peak = spa_upmix_absf((float)sample[ch]);
    if (peak * max_col_norm <= kCabinSampleLimit &&
        (!adjust_lfe ||
         spa_upmix_absf(lfe_sub_lr) + 1.412537545f * spa_upmix_absf(sample[3]) <= kCabinSampleLimit))
        return;

    /* Phantom-centre spillover: if C exceeds the channel ceiling (or overflows
     * J525 bus 2 = 0.404(L+R) + 0.718 C) while L, R and bus 0/1 still
     * have room in the same polarity, spill the excess back into L and R at
     * 1/sqrt(2) before touching the whole mix. */
    {
        const float lim = kCabinSampleLimit - 8.0f;
        const float abs_c = spa_upmix_absf(sample[2]);

        if (abs_c > 0.0f) {
            const float sgn = sample[2] >= 0.0f ? 1.0f : -1.0f;
            const float l_proj = sample[0] * sgn;
            const float r_proj = sample[1] * sgn;
            const float max_lr = l_proj > r_proj ? l_proj : r_proj;
            const float ds_cap = s_applied < kCabinMaxCentreSpill
                ? (kCabinMaxCentreSpill - s_applied) / (1.0f - s_applied) : 0.0f;
            float ds_want = abs_c > lim ? 1.0f - lim / abs_c : 0.0f;

            if (!clean_matrix) {
                const float bus2_proj = 0.4040f * (l_proj + r_proj) + 0.7180f * abs_c;
                /* Spilling ds*C changes bus2*sgn by (2*0.404*0.70710678 - 0.718)*ds*|C| = -0.14665772*ds*|C|. */
                if (bus2_proj > lim) {
                    const float ds_b2 = (bus2_proj - lim) / (0.14665772f * abs_c);
                    if (ds_b2 > ds_want) ds_want = ds_b2;
                }
            }
            if (ds_want > 0.0f && max_lr < lim && ds_cap > 0.0f) {
                float ds_room = (lim - max_lr) / (kCabinCentreSpillGain * abs_c);
                if (clean_matrix) {
                    const float bus01_max = 0.8360f * max_lr;
                    const float ds_room_b01 = bus01_max < lim
                        ? (lim - bus01_max) / (0.8360f * kCabinCentreSpillGain * abs_c) : 0.0f;
                    if (ds_room_b01 < ds_room) ds_room = ds_room_b01;
                } else {
                    const float bus01_max = 0.8360f * max_lr + 0.5270f * abs_c;
                    /* Spilling ds*C increases bus0/1*sgn by (0.836*0.70710678 - 0.527)*ds*|C| = +0.06414127*ds*|C|. */
                    const float ds_room_b01 = bus01_max < lim
                        ? (lim - bus01_max) / (0.06414127f * abs_c) : 0.0f;
                    if (ds_room_b01 < ds_room) ds_room = ds_room_b01;
                }
                {
                    float ds = ds_want < ds_room ? ds_want : ds_room;

                    if (ds > ds_cap) ds = ds_cap;
                    if (ds > 0.0f) {
                        const float c = sample[2];
                        const float spill = kCabinCentreSpillGain * ds * c;

                        sample[0] = spa_upmix_guard_q(sample[0] + spill, quantize_s16);
                        sample[1] = spa_upmix_guard_q(sample[1] + spill, quantize_s16);
                        sample[2] = spa_upmix_guard_q(c * (1.0f - ds), quantize_s16);
                        if (held) {
                            const float s_new = 1.0f - (1.0f - s_applied) * (1.0f - ds);
                            if (s_new > held[2]) held[2] = s_new;
                        }
                    }
                }
            }
        }
    }

    if (adjust_lfe) {
        float limited = (float)sample[3];
        /* Never synthesize extra LFE or reverse its sign to repair overload. */
        float minimum = limited < 0.0f ? limited : 0.0f;
        float maximum = limited > 0.0f ? limited : 0.0f;
        {
            /* Bound both the MOST LFE channel rail (bus 3 = 1.0 * LFE)
             * and physical <65 Hz sub excursion |lfe_sub_lr + 1.4125 * LFE|. */
            const float low_sub = (-kCabinSampleLimit - lfe_sub_lr) * (1.0f / 1.412537545f);
            const float high_sub = (kCabinSampleLimit - lfe_sub_lr) * (1.0f / 1.412537545f);
            if (-kCabinSampleLimit > minimum) minimum = -kCabinSampleLimit;
            if (kCabinSampleLimit < maximum) maximum = kCabinSampleLimit;
            if (low_sub > minimum) minimum = low_sub;
            if (high_sub < maximum) maximum = high_sub;
        }
        if (quantize_s16) { minimum = ceilf(minimum); maximum = floorf(maximum); }
        if (minimum <= maximum) {
            if (limited < minimum) limited = minimum;
            if (limited > maximum) limited = maximum;
            sample[3] = limited;
        }
        /* If LFE alone cannot repair it, preserve the candidate for the
         * stages below. Returning LFE=0 is not a rail guarantee. */
    }

    /* The table is input-major, so one row is the eight bus coefficients of one
     * channel: the 8x6 product is six scaled row accumulations, kept apart as
     * the part the rears add and the rest.  This is the per-frame cost that the
     * early-out cannot remove on loud material, which is exactly when the
     * realtime deadline is at risk. */
#if SPA_UPMIX_HAVE_NEON
    {
        float32x4_t low = vdupq_n_f32(0.0f), high = vdupq_n_f32(0.0f);

        for (ch = 0; ch < 4; ++ch) {
            float32x4_t scale = vdupq_n_f32((float)sample[ch]);

            low = vaddq_f32(low, vmulq_f32(vld1q_f32(&m[ch][0]), scale));
            high = vaddq_f32(high, vmulq_f32(vld1q_f32(&m[ch][4]), scale));
        }
        vst1q_f32(front, low);
        vst1q_f32(front + 4, high);
        low = vmulq_n_f32(vld1q_f32(&m[4][0]), (float)sample[4]);
        high = vmulq_n_f32(vld1q_f32(&m[4][4]), (float)sample[4]);
        low = vaddq_f32(low, vmulq_n_f32(vld1q_f32(&m[5][0]), (float)sample[5]));
        high = vaddq_f32(high, vmulq_n_f32(vld1q_f32(&m[5][4]), (float)sample[5]));
        vst1q_f32(rear, low);
        vst1q_f32(rear + 4, high);
    }
#else
    for (bus = 0; bus < 8; ++bus) {
        front[bus] = 0.0f;
        for (ch = 0; ch < 4; ++ch) front[bus] += m[ch][bus] * sample[ch];
        rear[bus] = m[4][bus] * sample[4] + m[5][bus] * sample[5];
    }
#endif
    /* Rears alone: the largest gain in [0, 1] that brings every bus the fronts
     * leave room on back under the limit (eight S16 units of margin, as below). */
    for (bus = 0; bus < 8; ++bus) {
        const float value = front[bus] + rear[bus];
        const float room = kCabinSampleLimit - 8.0f - spa_upmix_absf(front[bus]);

        if (spa_upmix_absf(value) <= kCabinSampleLimit - 8.0f || room <= 0.0f) continue;
        /* |front + g rear| <= |front| + g |rear|: sufficient, and exact when
         * both pull the same way, which is the case that overflows */
        if (room < rear_gain * spa_upmix_absf(rear[bus]))
            rear_gain = room / spa_upmix_absf(rear[bus]);
    }
    {
        /* Pure Ls/Rs MOST channel rail inside the rear stage: with bus4/5 at
         * 1.339x, an anti-phase transient can stay below |0.475 L + 1.339 Ls|
         * while |Ls| > 0.985 FS; catch it in held[1] so it never reaches held[0]. */
        const float lim_r = kCabinSampleLimit - 8.0f;
        const float abs_ls = spa_upmix_absf(sample[4]);
        const float abs_rs = spa_upmix_absf(sample[5]);

        if (rear_gain * abs_ls > lim_r) rear_gain = lim_r / abs_ls;
        if (rear_gain * abs_rs > lim_r) rear_gain = lim_r / abs_rs;
    }
    if (rear_gain < 1.0f) {
        /* The rears take kCabinRearShare of what they would need alone (all of
         * it now) and the linked stage below takes what is left from everything:
         * the front's own overflow.  Shared half and half this was a front that
         * pumped with the rear on loud masters (-1.7 to -3 dB on rock at full
         * scale, a tester's "compressed"). */
        rear_gain = 1.0f - kCabinRearShare * (1.0f - rear_gain);
        sample[4] = spa_upmix_guard_q(sample[4] * rear_gain, quantize_s16);
        sample[5] = spa_upmix_guard_q(sample[5] * rear_gain, quantize_s16);
        for (bus = 0; bus < 8; ++bus) rear[bus] *= rear_gain;
        if (held) held[1] = 1.0f - (1.0f - held[1]) * rear_gain;   /* instant attack */
    }

    peak = 0.0f;
    bind = 8;                       /* a channel rail, unless a bus or the sub excursion is the strict argmax */
    for (ch = 0; ch < 6; ++ch)
        if (fabsf((float)sample[ch]) > peak) peak = fabsf((float)sample[ch]);
    for (bus = 0; bus < 8; ++bus)
        if (fabsf(front[bus] + rear[bus]) > peak) {
            peak = fabsf(front[bus] + rear[bus]);
            bind = (int)bus;
        }
    if (adjust_lfe) {
        const float sub_peak = fabsf(lfe_sub_lr + 1.412537545f * sample[3]);
        if (sub_peak > peak) { peak = sub_peak; bind = 9; }
    }
    if (peak > kCabinSampleLimit) {
        /* Eight S16 units reserve more than the largest row's aggregate
         * truncation error, including cancellation and float roundoff. */
        float gain = (kCabinSampleLimit - 8.0f) / peak;
        for (ch = 0; ch < 6; ++ch)
            sample[ch] = spa_upmix_guard_q(sample[ch] * gain, quantize_s16);
        if (held) {
            held[0] = 1.0f - (1.0f - held[0]) * gain;   /* instant attack */
            if (!clean_matrix) {   /* bus 2's own share of this event: the centre trim takes it back */
                const float bus2 = fabsf(front[2] + rear[2]);

                if (bus2 > kCabinSampleLimit - 8.0f) {
                    const float gain2 = (kCabinSampleLimit - 8.0f) / bus2;

                    held[3] = 1.0f - (1.0f - held[3]) * gain2;
                }
            }
            held[4] = (float)bind;
        }
    }
}

static void spa_upmix_cabin_guard_s16(int16_t sample[6], int adjust_lfe, float *held, int clean_matrix)
{
    float f[6];
    unsigned ch;

    for (ch = 0; ch < 6; ++ch) f[ch] = (float)sample[ch];
    spa_upmix_cabin_guard(f, adjust_lfe, 0.0f, held, 1, clean_matrix);
    for (ch = 0; ch < 6; ++ch) sample[ch] = spa_upmix_float_to_s16(f[ch]);
}

#ifdef SPA_STEREO_UPMIX_TESTING
void spa_stereo_upmix_test_guard_s16(int16_t sample[6], int adjust_lfe)
{ spa_upmix_cabin_guard_s16(sample, adjust_lfe, NULL, 0); }
#endif

/* NaN lands on lo: the comparisons fail and the setter never stores it. */
static float spa_upmix_clampf(float value, float lo, float hi)
{
    return value >= lo ? (value <= hi ? value : hi) : lo;
}

void spa_stereo_upmix_config_set_scene_alpha(struct spa_stereo_upmix_config *config, float value)
{ if (config) config->scene.alpha = spa_upmix_clampf(value, 0.0f, 1.0f); }
void spa_stereo_upmix_config_set_scene_inst_alpha(struct spa_stereo_upmix_config *config, float value)
{ if (config) config->scene.inst_alpha = spa_upmix_clampf(value, 0.0f, 1.0f); }
void spa_stereo_upmix_config_set_scene_inst_gamma(struct spa_stereo_upmix_config *config, float value)
{ if (config) config->scene.inst_gamma = spa_upmix_clampf(value, 0.1f, 4.0f); }
void spa_stereo_upmix_config_set_scene_inst_gamma_lo(struct spa_stereo_upmix_config *config, float value)
{ if (config) config->scene.inst_gamma_lo = value > 0.0f ? spa_upmix_clampf(value, 0.1f, 4.0f) : 0.0f; }
void spa_stereo_upmix_config_set_scene_duck_depth(struct spa_stereo_upmix_config *config, float value)
{ if (config) config->scene.duck_depth = spa_upmix_clampf(value, 0.0f, 1.0f); }
void spa_stereo_upmix_config_set_scene_rear_delay_ms(struct spa_stereo_upmix_config *config, float value)
{ if (config) config->scene.rear_delay_ms = spa_upmix_clampf(value, -50.0f, 50.0f); }
void spa_stereo_upmix_config_set_scene_sigma_min(struct spa_stereo_upmix_config *config, float value)
{ if (config) config->scene.sigma_min = spa_upmix_clampf(value, 0.01f, 1.0f); }
void spa_stereo_upmix_config_set_scene_side_lp_hz(struct spa_stereo_upmix_config *config, float value)
{ if (config) config->scene.side_lp_hz = value > 0.0f ? spa_upmix_clampf(value, 1000.0f, 24000.0f) : 0.0f; }
void spa_stereo_upmix_config_set_scene_bleed_cancel(struct spa_stereo_upmix_config *config, float value)
{ if (config) config->scene.bleed_cancel = spa_upmix_clampf(value, 0.0f, 0.5f); }
/* front_keep_db 1.5 dB (NORMAL; INTENSE has its own in spa_upmix_apply_level), wide_pair 0.35
 * (0.55 on INTENSE) for double-tracked stereo pairs, inst_gamma_lo 1.5 below 700 Hz to keep chest
 * vocals and snare body out of the rears, bleed_cancel 0.15 (> 190 Hz) against J525 Bank 1's
 * -3 dB front -> rear bleed. */
void spa_stereo_upmix_config_set_vehicle_scene(struct spa_stereo_upmix_config *config)
{
    spa_stereo_upmix_config_set_scene_front_keep_db(config, 1.5f);
    spa_stereo_upmix_config_set_scene_wide_pair(config, 0.35f);
    spa_stereo_upmix_config_set_scene_inst_gamma_lo(config, 1.5f);
    spa_stereo_upmix_config_set_scene_bleed_cancel(
        config, (config && config->profile == SPA_UPMIX_PROFILE_CLEAR_512) ? 0.0f : 0.15f);
}

void spa_stereo_upmix_config_set_profile(struct spa_stereo_upmix_config *config,
                                         enum spa_upmix_profile profile)
{
    if (!config) return;
    if (profile != SPA_UPMIX_PROFILE_STOCK_51 &&
        profile != SPA_UPMIX_PROFILE_CLEAR_512)
        profile = SPA_UPMIX_PROFILE_STOCK_51;
    config->profile = profile;
    spa_stereo_upmix_config_set_scene_bleed_cancel(
        config, profile == SPA_UPMIX_PROFILE_CLEAR_512 ? 0.0f : 0.15f);
}

void spa_stereo_upmix_config_set_output_channels(struct spa_stereo_upmix_config *config,
                                                 uint32_t channels)
{
    if (!config) return;
    if (channels == SPA_STEREO_UPMIX_OUTPUT_CHANNELS ||
        channels == SPA_STEREO_UPMIX_MAX_OUTPUT_CHANNELS)
        config->output_channels = channels;
}

const char *spa_upmix_profile_name(enum spa_upmix_profile profile)
{
    return profile == SPA_UPMIX_PROFILE_CLEAR_512 ? "clear_512" : "stock_51";
}

void spa_stereo_upmix_config_set_scene_front_keep_db(struct spa_stereo_upmix_config *config, float value)
{ if (config) config->scene.front_keep_db = value > 0.0f ? spa_upmix_clampf(value, 0.5f, 12.0f) : 0.0f; }
void spa_stereo_upmix_config_set_scene_centre(struct spa_stereo_upmix_config *config, float value)
{ if (config) config->scene_centre = spa_upmix_clampf(value, 0.0f, 1.0f); }
void spa_stereo_upmix_config_set_scene_dynamics(struct spa_stereo_upmix_config *config, float value)
{ if (config) config->scene_dynamics = spa_upmix_clampf(value, 0.0f, 1.0f); }
void spa_stereo_upmix_config_set_scene_rear_floor_db(struct spa_stereo_upmix_config *config, float value)
{ if (config) config->scene_rear_floor_db = value > 0.0f ? spa_upmix_clampf(value, 3.0f, 20.0f) : 0.0f; }
void spa_stereo_upmix_config_set_scene_front_side_keep(struct spa_stereo_upmix_config *config, float value)
{ if (config) config->scene_front_side_keep = spa_upmix_clampf(value, 0.05f, 0.85f); }
void spa_stereo_upmix_config_set_scene_place_commit(struct spa_stereo_upmix_config *config, float value)
{ if (config) config->scene_place_commit = spa_upmix_clampf(value, 0.0f, 1.0f); }
void spa_stereo_upmix_config_set_scene_centre_gate(struct spa_stereo_upmix_config *config, float value)
{ if (config) config->scene_centre_gate = spa_upmix_clampf(value, 0.0f, 1.0f); }
void spa_stereo_upmix_config_set_scene_lookahead(struct spa_stereo_upmix_config *config, uint32_t controls)
{ if (config) config->scene_lookahead = controls > SPA_SCENE_LOOKAHEAD_MAX ? SPA_SCENE_LOOKAHEAD_MAX : controls; }
uint32_t spa_stereo_upmix_scene_latency_frames(const struct spa_stereo_upmix_config *config)
{ return SPA_SCENE_LATENCY_FRAMES + (config ? config->scene_lookahead : 0u) * SCENE_MASK_HOP; }
void spa_stereo_upmix_config_set_scene_wide_pair(struct spa_stereo_upmix_config *config, float alpha)
{
    if (!config) return;
    config->scene.wide_pair = alpha > 0.0f ? 1 : 0;
    config->scene.wide_pair_alpha = alpha > 0.0f ? spa_upmix_clampf(alpha, 0.05f, 1.0f) : 0.5f;
}

void spa_stereo_upmix_config_set_scene_mask_blob(struct spa_stereo_upmix_config *config,
                                                 const void *blob, size_t bytes)
{
    const struct scene_mask_weights *w = (const struct scene_mask_weights *)blob;

    if (!config) return;
    /* the same checks scene_mask_init() makes, so init() can never fail on the blob */
    config->scene_mask_blob = w && bytes == sizeof(*w) && scene_mask_weights_valid(w) ? w : NULL;
}

void spa_stereo_upmix_config_set_scene_voc(struct spa_stereo_upmix_config *config, struct scene_voc *voc)
{
    if (config) config->scene_voc = voc;
}

void spa_stereo_upmix_config_set_scene_mask_provider(struct spa_stereo_upmix_config *config,
                                                     const struct spa_scene_mask_provider *provider)
{
    if (config) config->scene_mask_provider = provider;
}

/* A scene config is valid iff the setters leave it unchanged (one place holds
 * the ranges) and the frame geometry is the engine's. */
static int spa_scene_config_valid(const struct spa_stereo_upmix_config *config)
{
    struct spa_stereo_upmix_config probe = *config;

    spa_stereo_upmix_config_set_scene_alpha(&probe, probe.scene.alpha);
    spa_stereo_upmix_config_set_scene_inst_alpha(&probe, probe.scene.inst_alpha);
    spa_stereo_upmix_config_set_scene_inst_gamma(&probe, probe.scene.inst_gamma);
    spa_stereo_upmix_config_set_scene_inst_gamma_lo(&probe, probe.scene.inst_gamma_lo);
    spa_stereo_upmix_config_set_scene_duck_depth(&probe, probe.scene.duck_depth);
    spa_stereo_upmix_config_set_scene_rear_delay_ms(&probe, probe.scene.rear_delay_ms);
    spa_stereo_upmix_config_set_scene_sigma_min(&probe, probe.scene.sigma_min);
    spa_stereo_upmix_config_set_scene_side_lp_hz(&probe, probe.scene.side_lp_hz);
    spa_stereo_upmix_config_set_scene_bleed_cancel(&probe, probe.scene.bleed_cancel);
    spa_stereo_upmix_config_set_scene_front_keep_db(&probe, probe.scene.front_keep_db);
    spa_stereo_upmix_config_set_scene_wide_pair(&probe, probe.scene.wide_pair ? probe.scene.wide_pair_alpha : 0.0f);
    spa_stereo_upmix_config_set_scene_centre(&probe, probe.scene_centre);
    spa_stereo_upmix_config_set_scene_dynamics(&probe, probe.scene_dynamics);
    spa_stereo_upmix_config_set_scene_rear_floor_db(&probe, probe.scene_rear_floor_db);
    spa_stereo_upmix_config_set_scene_front_side_keep(&probe, probe.scene_front_side_keep);
    spa_stereo_upmix_config_set_scene_place_commit(&probe, probe.scene_place_commit);
    spa_stereo_upmix_config_set_scene_lookahead(&probe, probe.scene_lookahead);
    spa_stereo_upmix_config_set_scene_centre_gate(&probe, probe.scene_centre_gate);
    return config->scene.n_fft == SCENE_NFFT && config->scene.hop == SCENE_HOP &&
           memcmp(&probe.scene, &config->scene, sizeof(probe.scene)) == 0 &&
           probe.scene_centre == config->scene_centre &&
           probe.scene_dynamics == config->scene_dynamics &&
           probe.scene_rear_floor_db == config->scene_rear_floor_db &&
           probe.scene_front_side_keep == config->scene_front_side_keep &&
           probe.scene_place_commit == config->scene_place_commit &&
           probe.scene_lookahead == config->scene_lookahead &&
           probe.scene_centre_gate == config->scene_centre_gate;
}

static int spa_upmix_config_valid(const struct spa_stereo_upmix_config *config)
{
    if (!config) return SPA_STEREO_UPMIX_ERROR_ARGUMENT;
    if (!spa_stereo_upmix_backend_supported(config->backend))
        return SPA_STEREO_UPMIX_ERROR_UNSUPPORTED;
    if (config->sample_rate_hz != SPA_STEREO_UPMIX_SAMPLE_RATE ||
        config->front_gain_q15 > UINT32_C(32768) ||
        config->lfe_gain_q15 > SPA_STEREO_UPMIX_LFE_Q15_MAX ||
        config->lfe_enabled > 1u ||
        config->level < 0 || config->level >= SPA_UPMIX_LEVEL_COUNT ||
        (config->profile != SPA_UPMIX_PROFILE_STOCK_51 &&
         config->profile != SPA_UPMIX_PROFILE_CLEAR_512) ||
        (config->output_channels != SPA_STEREO_UPMIX_OUTPUT_CHANNELS &&
         config->output_channels != SPA_STEREO_UPMIX_MAX_OUTPUT_CHANNELS))
        return SPA_STEREO_UPMIX_ERROR_CONFIG;
    if (config->backend == SPA_STEREO_UPMIX_SCENE && !spa_scene_config_valid(config))
        return SPA_STEREO_UPMIX_ERROR_CONFIG;
    if (config->scene_mask_provider &&
        (!config->scene_mask_provider->submit ||
         !config->scene_mask_provider->receive ||
         !config->scene_mask_provider->reset))
        return SPA_STEREO_UPMIX_ERROR_CONFIG;

    /* Config bounds are not a matrix-headroom proof. S16 uses the linked
     * frame guard; float callers must apply post-synthesis protection. */
    return SPA_STEREO_UPMIX_OK;
}

static int spa_upmix_ranges_overlap(const void *left, size_t left_size,
                                    const void *right, size_t right_size)
{
    uintptr_t left_begin = (uintptr_t)left;
    uintptr_t right_begin = (uintptr_t)right;
    uintptr_t left_end;
    uintptr_t right_end;

    if (left_size == 0 || right_size == 0) return 0;
    if (left_size > UINTPTR_MAX - left_begin ||
        right_size > UINTPTR_MAX - right_begin)
        return 1;
    left_end = left_begin + left_size;
    right_end = right_begin + right_size;
    return left_begin < right_end && right_begin < left_end;
}

void spa_stereo_upmix_default_config(struct spa_stereo_upmix_config *config)
{
    if (!config) return;
    config->sample_rate_hz = SPA_STEREO_UPMIX_SAMPLE_RATE;
    config->front_gain_q15 = SPA_STEREO_UPMIX_FRONT_Q15_DEFAULT;
    config->lfe_gain_q15 = SPA_STEREO_UPMIX_LFE_Q15_DEFAULT;
    config->lfe_enabled = 0;
    config->backend = SPA_STEREO_UPMIX_OFF;
    scene_config_defaults(&config->scene);
    config->scene_mask_blob = NULL;
    config->scene_mask_provider = NULL;
    config->scene_voc = NULL;
    config->level = SPA_UPMIX_LEVEL_NORMAL;
    config->scene_centre = 1.0f;
    config->scene_dynamics = 1.0f;
    config->scene_rear_floor_db = 10.0f;
    config->scene_front_side_keep = 0.50f;
    config->scene_place_commit = 1.0f;
    config->scene_centre_gate = 1.0f;
    config->scene_lookahead = 0u;
    config->profile = SPA_UPMIX_PROFILE_STOCK_51;
    config->output_channels = SPA_STEREO_UPMIX_OUTPUT_CHANNELS;
}

void spa_stereo_upmix_config_set_lfe(
    struct spa_stereo_upmix_config *config, int enabled)
{
    if (!config) return;
    config->lfe_enabled = enabled ? 1u : 0u;
    config->front_gain_q15 = enabled
        ? SPA_STEREO_UPMIX_FRONT_Q15_LFE_DEFAULT
        : SPA_STEREO_UPMIX_FRONT_Q15_DEFAULT;
}

int spa_stereo_upmix_backend_supported(enum spa_stereo_upmix_backend backend)
{
    return backend == SPA_STEREO_UPMIX_OFF ||
           backend == SPA_STEREO_UPMIX_SCENE;
}

int spa_stereo_upmix_scene_set_mask(struct spa_stereo_upmix *state,
                                    const float *elig, const float *prot,
                                    int bins)
{
    if (!state) return SPA_STEREO_UPMIX_ERROR_ARGUMENT;
    if (state->_initialized != SPA_STEREO_UPMIX_MAGIC)
        return SPA_STEREO_UPMIX_ERROR_NOT_INITIALIZED;
    if (state->config.backend != SPA_STEREO_UPMIX_SCENE)
        return SPA_STEREO_UPMIX_ERROR_UNSUPPORTED;
    scene_engine_set_mask(&state->_runtime._scene, elig, prot, bins);
    return SPA_STEREO_UPMIX_OK;
}

#ifndef SPA_UPMIX_CTRIM_QUIET_S
#define SPA_UPMIX_CTRIM_QUIET_S 10.0f /* the centre trim: the linked guard stage must be idle this long before the move is given back */
#endif

int spa_stereo_upmix_scene_track_change(struct spa_stereo_upmix *state)
{
    if (!state) return SPA_STEREO_UPMIX_ERROR_ARGUMENT;
    if (state->_initialized != SPA_STEREO_UPMIX_MAGIC)
        return SPA_STEREO_UPMIX_ERROR_NOT_INITIALIZED;
    if (state->config.backend != SPA_STEREO_UPMIX_SCENE)
        return SPA_STEREO_UPMIX_ERROR_UNSUPPORTED;
    /* The engine only; the net's stream carries on, on the audio thread and
     * on the worker alike (a reset() is what re-primes it). */
    scene_engine_reset(&state->_runtime._scene);
    /* the swell is relative to this song: the next one starts from its own level */
    state->_runtime._dyn_energy_short = state->_runtime._dyn_energy_long = 0.0f;
    state->_runtime._dyn_hops = 0u;
    state->_runtime._dyn_swell = 1.0f;
    /* The centre trim belonged to the last song too: every song starts with its
     * voice in C, whatever played before it, and a loud one takes it back within
     * 0.3 s exactly as the first song of a stream does.  ponytail: no carry-over
     * rule; add one if that first duck is heard at the starts of a loud album. */
    state->_runtime._centre_trim = 0.0f;
    state->_runtime._centre_quiet = 0.0f;
    state->_runtime._guard_reduction[3] = 0.0f;   /* bus 2's ask of the last song (never applied, only fed to the trim) */
    state->_runtime._scene.centre_scale = 1.0f;
    memset(state->_runtime._bus_r_hist, 0, sizeof(state->_runtime._bus_r_hist));
    state->_runtime._bus_r_count = 0u;
    state->_runtime._bus_tick = 0u;
    state->_runtime._bus_hop_peak = 0.0f;
    state->_runtime._bus_tx = 1.0f;
    state->_runtime._bus_floor_yield = 1.0f;
    return SPA_STEREO_UPMIX_OK;
}

/* SCENE: arm the engine (init(): tables + state; reset(): the state only, the
 * tables are kept because a reset runs inside the realtime period callback),
 * the mask net (init from the blob; reset = a fresh stream; with a provider
 * the worker owns the net and gets the generation instead), the FIFO primed
 * with the latency of zeros and the accumulator half full of zeros
 * (SPA_SCENE_MASK_PREFILL_FRAMES).  The engine refuses only what the public
 * scene fields can still express (erb_pool 0, unmix without cluster): a config
 * error at init(). */
static void spa_upmix_set_tune_target(struct spa_stereo_upmix *state, int level);
static void spa_upmix_apply_level(struct spa_stereo_upmix *state);
static void spa_upmix_glide_tuning(struct spa_stereo_upmix *state, size_t frames, int land);

static void spa_upmix_reset_runtime_dsp(struct spa_stereo_upmix_runtime *rt)
{
    memset(rt, 0, offsetof(struct spa_stereo_upmix_runtime, _scene));
    rt->_lfe_polarity = 1.0f;
    rt->_lfe_target_polarity = 1.0f;
    rt->_lfe_dynamic_gain = 0.96f;
    rt->_ht_smooth = 1.0f;
    rt->_bus_tx = 1.0f;
    rt->_bus_floor_yield = 1.0f;
}

/* Signed difference (a - b) on the 1..UINT32_MAX sequence ring (which skips 0 on wrap). */
static int32_t spa_smw_seq_diff(uint32_t a, uint32_t b)
{
    int32_t d = (int32_t)(a - b);
    if (d > 0 && a < b) d--;
    else if (d < 0 && a > b) d++;
    return d;
}

/* A fresh stream for the worker's net: its state is reset and the rows of the
 * stream before are never accepted. */
static void spa_scene_new_mask_stream_conf(struct spa_stereo_upmix *state, float initial_conf)
{
    /* Process-wide, so every init() and reset() of any instance is a generation
     * the worker has never seen: a worker reused across init() (the realtime
     * path keeps its one) resets its net and its old rows are never accepted. */
    static volatile uint32_t generation_counter;
    struct spa_stereo_upmix_runtime *rt = &state->_runtime;
    const struct spa_scene_mask_provider *provider = state->config.scene_mask_provider;

    do {
        rt->_scene_mask_generation =
            __atomic_add_fetch(&generation_counter, 1u, __ATOMIC_RELAXED);
    } while (!rt->_scene_mask_generation);
    if (provider) provider->reset(provider->context, rt->_scene_mask_generation);
    rt->_scene_mask_sequence = 0;
    rt->_scene_mask_primed_cnt = 0;
    rt->_scene_mask_last_row_seq = 0;
    rt->_scene_mask_age = 0;
    rt->_scene_mask_busy_win = 0;
    rt->_scene_mask_dsp_only_rem = 0;
    rt->_scene.mask_conf = initial_conf;
    memset(&rt->_scene_mask_row, 0, sizeof(rt->_scene_mask_row));
}

static void spa_scene_new_mask_stream(struct spa_stereo_upmix *state)
{
    spa_scene_new_mask_stream_conf(state, 1.0f);
}

static int spa_scene_arm(struct spa_stereo_upmix *state, int first, int keep_dry)
{
    struct spa_stereo_upmix_runtime *rt = &state->_runtime;
    const struct spa_scene_mask_provider *provider = state->config.scene_mask_provider;
    int status = 0;

    if (first) {
        status = scene_engine_init(&rt->_scene, &state->config.scene);
        if (status == 0) {
            /* The top stays with the front tweeters: nothing is taken out of the front above 10 kHz,
             * all of it below 6 kHz.  The rear has its top from the air term, which is a copy. */
            int k;
            for (k = 0; k < SCENE_BINS; k++)
                rt->_scene.tx_top[k] = 1.0f - spa_upmix_smoothstep(rt->_scene.freqs[k], 6000.0f, 10000.0f);
        }
        rt->_scene_mask_on = provider != NULL || state->config.scene_voc != NULL ||
            (state->config.scene_mask_blob &&
             scene_mask_init(&rt->_scene_mask, state->config.scene_mask_blob) == 0);
        if (!provider && state->config.scene_voc) scene_voc_reset(state->config.scene_voc);
    } else {
        scene_engine_reset_state(&rt->_scene);
        if (rt->_scene_mask_on && !provider) scene_mask_reset(&rt->_scene_mask);
        if (rt->_scene_mask_on && !provider && state->config.scene_voc) scene_voc_reset(state->config.scene_voc);
    }
    rt->_scene.tx_scale = 1.0f;
    rt->_scene.centre_scale = 1.0f;
    rt->_scene.centre_clean_matrix =
        state->config.profile == SPA_UPMIX_PROFILE_CLEAR_512 ? 1 : 0;
    rt->_scene.gate_on = state->config.scene_centre_gate > 0.0f;
    spa_scene_new_mask_stream(state);
    memset(rt->_scene_fifo, 0, sizeof(rt->_scene_fifo));
    rt->_scene_fifo_count = SPA_SCENE_LATENCY_FRAMES;
    if (!keep_dry) {
        memset(rt->_dry_ring, 0, sizeof(rt->_dry_ring));
        rt->_dry_pos = 0;
        memset(rt->_look_ring, 0, sizeof(rt->_look_ring));
        for (size_t j = 0; j < sizeof(rt->_look_gain_ring) / sizeof(rt->_look_gain_ring[0]); j++)
            rt->_look_gain_ring[j] = 1.0f;
        rt->_look_pos = 0;
    }
    memset(rt->_scene_mask_acc, 0, sizeof(rt->_scene_mask_acc));
    rt->_scene_mask_fill = SPA_SCENE_MASK_PREFILL_FRAMES;
    rt->_scene_pushed = 0;
    rt->_scene_lfe_bass = 0.0f;
    rt->_scene_lfe_drum = 0.0f;
    return status == 0 ? SPA_STEREO_UPMIX_OK : SPA_STEREO_UPMIX_ERROR_CONFIG;
}

int spa_stereo_upmix_init(struct spa_stereo_upmix *state,
                          const struct spa_stereo_upmix_config *config)
{
    struct spa_stereo_upmix_config saved;
    int status, k;

    if (!state || !config) return SPA_STEREO_UPMIX_ERROR_ARGUMENT;
    status = spa_upmix_config_valid(config);
    if (status != SPA_STEREO_UPMIX_OK) return status;
    saved = *config;
    /* SCENE leaves at the engine's levels; front_gain_q15 is only the LFE
     * assist's paired front headroom. */
    if (saved.backend == SPA_STEREO_UPMIX_SCENE && !saved.lfe_enabled)
        saved.front_gain_q15 = 32768u;
    memset(state, 0, sizeof(*state));
    state->config = saved;
    if (saved.backend == SPA_STEREO_UPMIX_SCENE) {
        status = spa_scene_arm(state, 1, 0);
        if (status != SPA_STEREO_UPMIX_OK) return status;
    }
    spa_upmix_reset_runtime_dsp(&state->_runtime);
    /* start at the configured level, tuned and without a fade */
    spa_upmix_set_tune_target(state, saved.level == SPA_UPMIX_LEVEL_INTENSE
                              ? SPA_UPMIX_LEVEL_INTENSE : SPA_UPMIX_LEVEL_NORMAL);
    for (k = 0; k < SPA_UPMIX_TUNE_SLOTS; k++) state->_tune[k] = state->_tune_target[k];
    state->_tune_t = 1.0f;
    state->_level_applied = saved.level;
    state->_level_req = saved.level;
    state->_height_req = 1;
    if (saved.backend == SPA_STEREO_UPMIX_SCENE)
        spa_upmix_glide_tuning(state, 0, 1);
    state->_wet = saved.level != SPA_UPMIX_LEVEL_OFF ? 1.0f : 0.0f;
    state->_initialized = SPA_STEREO_UPMIX_MAGIC;
    return SPA_STEREO_UPMIX_OK;
}

int spa_stereo_upmix_reset(struct spa_stereo_upmix *state)
{
    int level;

    if (!state) return SPA_STEREO_UPMIX_ERROR_ARGUMENT;
    if (state->_initialized != SPA_STEREO_UPMIX_MAGIC)
        return SPA_STEREO_UPMIX_ERROR_NOT_INITIALIZED;
    level = __atomic_load_n(&state->_level_req, __ATOMIC_RELAXED);
    if (level < 0 || level >= SPA_UPMIX_LEVEL_COUNT) level = SPA_UPMIX_LEVEL_NORMAL;
    /* Everything up to the SCENE part; the engine and the mask net keep their
     * tables and re-arm their state below (a reset runs inside the realtime
     * period callback: no table build, no 460 KB memset). */
    spa_upmix_reset_runtime_dsp(&state->_runtime);
    memset(state->_input_scratch, 0, sizeof(state->_input_scratch));
    memset(state->_scene_input_scratch, 0, sizeof(state->_scene_input_scratch));
    state->_level_applied = level;
    state->_wet = level != SPA_UPMIX_LEVEL_OFF ? 1.0f : 0.0f;   /* a new stream starts at its level */
    if (state->config.backend == SPA_STEREO_UPMIX_SCENE) {
        (void)spa_scene_arm(state, 0, 0);   /* same config init() accepted */
        if (level != SPA_UPMIX_LEVEL_OFF)
            spa_upmix_set_tune_target(state, level);
        spa_upmix_glide_tuning(state, 0, 1);
    }
    return SPA_STEREO_UPMIX_OK;
}

/* Rear dynamics: one gain on Ls/Rs that makes the scene move with the music
 * instead of sitting at one size.  Three parts, all from the input envelope:
 *
 *  - Swell.  The track's energy over SPA_DYN_SHORT_S against its energy over
 *    SPA_DYN_LONG_S: when the song itself rises (the band comes in, a chorus)
 *    the rear opens by up to kDynSwellDb; in a quiet passage it closes by as
 *    much on NORMAL and not at all on INTENSE (_tune[10]: the rear is a part
 *    of its own there and must not sag).  Half the level change in dB, so it follows the song and never an
 *    instrument; a track change starts it over.
 *  - Attack (NORMAL only).  On an onset (5 ms power over the 60 ms one) the
 *    rear is held back by kDynAttackDuck for the 10-40 ms the slower average
 *    needs to catch up, so the front arrives first and whole, and the room
 *    follows it (precedence).  INTENSE has no hold: there the ear places a
 *    part by its attack, and a part moved to the rear must keep its own.
 *  - Tail.  While the input decays (5 ms power under the 300 ms one) the rear
 *    is lifted by up to kDynTailLift: the reverberation between phrases is
 *    what tells the size of the room, and it costs no instrument its place.
 *
 * The envelope is read SPA_DYN_LOOKAHEAD frames ahead of the output (the dry
 * ring holds the input), which is the time the gain smoother needs, so the
 * hold is in place when the onset arrives.  The depth of all three (and of the
 * LFE kick accent) belongs to the MMI level like the rest of the tuning:
 * INTENSE runs the swell and the tail at config.scene_dynamics, NORMAL at
 * kDynNormalShare of it, and it glides with a level change (_tune[7]).  The
 * attack hold has its own depth (_tune[8]): NORMAL's share on NORMAL, none on
 * INTENSE, where the rear is a part of its own and not the room behind the
 * front.  Depth 0 returns exactly 1. */
#define SPA_DYN_LOOKAHEAD 144u    /* frames, 3 ms */
#define SPA_DYN_HOP       256u
#define SPA_DYN_SHORT_S   3.0f
#define SPA_DYN_LONG_S    30.0f
static const float kDynSwellDb = 2.0f;
static const float kDynAttackDuck = 0.40f;   /* at depth 1; NORMAL runs half: -1.9 dB at a full onset */
static const float kDynTailLift = 0.33f;     /* +2.5 dB in a full decay */

/* Every SPA_DYN_HOP input frames (a fixed hop, so the result does not depend
 * on the caller's block size): the swell from the hop's mean square.  The long
 * average is a plain running mean until it has SPA_DYN_LONG_S behind it, so a
 * song is measured against itself from its first sound and not against
 * whatever level its first hop happened to have. */
static void spa_upmix_dynamics_hop(struct spa_stereo_upmix *state, float energy)
{
    struct spa_stereo_upmix_runtime *rt = &state->_runtime;
    const float hop_s = (float)SPA_DYN_HOP / (float)SCENE_SR;
    float a_long, db;

    if (energy < 1.0e-9f && rt->_dyn_hops == 0u) return;       /* the song has not started */
    if (rt->_dyn_hops < (uint32_t)(SPA_DYN_LONG_S / hop_s)) ++rt->_dyn_hops;
    a_long = 1.0f / (float)rt->_dyn_hops;
    if (rt->_dyn_hops == 1u) rt->_dyn_energy_short = energy;
    rt->_dyn_energy_short += (hop_s / SPA_DYN_SHORT_S) * (energy - rt->_dyn_energy_short);
    rt->_dyn_energy_long += a_long * (energy - rt->_dyn_energy_long);
    /* under -70 dBFS there is no song to follow */
    if (rt->_dyn_energy_long < 1.0e-7f || rt->_dyn_energy_short < 1.0e-9f) {
        rt->_dyn_swell = 1.0f;
        return;
    }
    db = 0.5f * 4.342944819f * logf(rt->_dyn_energy_short / rt->_dyn_energy_long);   /* half of 10 log10 */
    /* _tune[10]: how much of the closing half is left (1 on NORMAL, 0 on INTENSE) */
    if (db < -kDynSwellDb * state->_tune[10]) db = -kDynSwellDb * state->_tune[10];
    db = spa_upmix_bound(db, kDynSwellDb) * state->_tune[7];
    rt->_dyn_swell = expf(db * 0.1151292546f);                                        /* 10 ^ (db / 20) */
}

/* Once per output frame, with the input SPA_DYN_LOOKAHEAD frames ahead of it. */
static inline float spa_upmix_rear_dynamics(struct spa_stereo_upmix *state, float l, float r)
{
    struct spa_stereo_upmix_runtime *rt = &state->_runtime;
    const float depth = state->_tune[7];
    const float power = 0.5f * (l * l + r * r);
    float onset = 0.0f, tail = 0.0f, target;

    rt->_dyn_acc += power;
    if (++rt->_dyn_acc_n == SPA_DYN_HOP) {
        spa_upmix_dynamics_hop(state, rt->_dyn_acc * (1.0f / (float)SPA_DYN_HOP));
        rt->_dyn_acc = 0.0f;
        rt->_dyn_acc_n = 0u;
    }
    /* three plain averages of the power: 5 ms, 60 ms, 300 ms.  Equal on a
     * steady sound; the first runs ahead of the second for as long as an onset
     * lasts and falls under the third while the sound decays. */
    rt->_dyn_p5 += 0.0042f * (power - rt->_dyn_p5);
    rt->_dyn_p60 += 0.00035f * (power - rt->_dyn_p60);
    rt->_dyn_p300 += 0.00007f * (power - rt->_dyn_p300);
    if (rt->_dyn_p300 > 1.0e-8f) {         /* -80 dBFS: silence has no onset and no tail */
        onset = spa_upmix_smoothstep(rt->_dyn_p5 / (rt->_dyn_p60 + 1.0e-10f), 1.41f, 3.16f);   /* 1.5..5 dB over */
        /* Release the decay lift once 5 ms input power falls below -70..-80 dBFS so silence
         * between hits does not hold +2.5 dB of boost ready to amplify STFT pre-echo. */
        tail = spa_upmix_smoothstep(rt->_dyn_p5, 1.0e-8f, 1.0e-7f) *
               spa_upmix_smoothstep(rt->_dyn_p300 / (rt->_dyn_p5 + 1.0e-10f), 1.58f, 8.0f);    /* 2..9 dB under */
    }
    rt->_dyn_onset = onset;
    rt->_dyn_tail = tail;
    target = (rt->_dyn_swell > 0.0f ? rt->_dyn_swell : 1.0f) *
        (1.0f - state->_tune[8] * kDynAttackDuck * onset) * (1.0f + depth * kDynTailLift * tail);
    if (rt->_dyn_gain <= 0.0f) rt->_dyn_gain = target;      /* a zeroed runtime starts on the target */
    rt->_dyn_gain += 0.01f * (target - rt->_dyn_gain);       /* 2 ms: no zipper, inside the look-ahead */
    return rt->_dyn_gain;
}

/* Time-domain rear floor (INTENSE, scene_rear_floor_db under the front bus; 0 = off, default 10).
 * Where a stereo passage leaves the rear thin (on two car captures 2-6 % of the stereo blocks sat
 * more than 12 dB under the front, on a sparser excerpt 24 %; none with the floor), it adds a late,
 * decorrelated part of the lead-free front.  Band-limits (L, R, C, Ls, Rs) to 220-6000 Hz
 * (4th-order LR high-pass at 220 Hz + 2nd-order Butterworth low-pass at 6 kHz), cancels
 * centred vocal residue from the remaining front using C and the engine's 43 ms power-weighted
 * midband vocal posterior, delays Ls/Rs by 12.23/14.98 ms (outside front fusion, zero pre-echo),
 * decorrelates Ls and Rs through distinct prime Schroeder all-pass cascades (|H(f)| = 1), caps
 * gain at 1.0 with a vocal-free supply gate so gain never parks on a cap behind a solo singer,
 * and yields to spa_upmix_cabin_guard() both smoothly and per sample on J525 rear buses 6/7. */
static const struct spa_upmix_biquad_coefficients kFloorHp220 = {
    9.79842695874401426e-01f,
    -1.95968539174880285e+00f,
    9.79842695874401426e-01f,
    -1.95927903355744593e+00f,
    9.60091749940159556e-01f
};
static const struct spa_upmix_biquad_coefficients kFloorLp6000 = {
    9.76310729378174758e-02f,
    1.95262145875634952e-01f,
    9.76310729378174758e-02f,
    -9.42809041582063467e-01f,
    3.33333333333333315e-01f
};

static inline float spa_upmix_floor_bandpass(float x, float st[3][2])
{
    x = spa_upmix_biquad(x, st[0], &kFloorHp220);
    x = spa_upmix_biquad(x, st[1], &kFloorHp220);
    return spa_upmix_biquad(x, st[2], &kFloorLp6000);
}

static inline float spa_upmix_allpass(float x, float *buf, uint32_t len, uint32_t *pos, float g)
{
    const float d = buf[*pos];
    float w = x + g * d;
    const float y = d - g * w;

    if (w > -1.0e-20f && w < 1.0e-20f) w = 0.0f;
    buf[*pos] = spa_upmix_bound(w, 4.0f);
    if (++(*pos) == len) *pos = 0u;
    return y;
}

/* Shared 0..1 Normal-to-Intense glide. */
enum { kIntenseMix = 9 };

/* First-order high shelf, 7.2 kHz / -0.5 dB at the 48 kHz scene rate.
 * At full mix H(z) = 1 - 0.0377706 (1-z^-1)/(1-0.35041788 z^-1).
 * Keep the low-pass history warm through Normal for seamless level changes. */
static void spa_upmix_treble_shelf(struct spa_stereo_upmix *state, float o[6])
{
    float *low = state->_runtime._treble_lowpass;
    const float cut = 0.0377706f * state->_tune[kIntenseMix];
    for (int ch = 0; ch < SPA_STEREO_UPMIX_OUTPUT_CHANNELS; ch++) {
        if (ch == SPA_STEREO_UPMIX_CHANNEL_LFE) continue;
        const float high = o[ch] - low[ch];
        low[ch] += 0.64958212f * high;
        o[ch] -= cut * high;
    }
}

enum { SPA_HEIGHT_RAMP_FRAMES = 960 }; /* 20 ms raised-cosine live toggle ramp at 48 kHz */

static inline float spa_upmix_height_ramp_gain(uint32_t ramp)
{
    if (ramp == 0u) return 0.0f;
    if (ramp >= SPA_HEIGHT_RAMP_FRAMES) return 1.0f;
    return 0.5f * (1.0f - cosf(3.14159265358979323846f * (float)ramp * (1.0f / (float)SPA_HEIGHT_RAMP_FRAMES)));
}

static void spa_upmix_rear_floor(struct spa_stereo_upmix *state, float o[6], float prog_gain,
                                 float ahead_l, float ahead_r)
{
    struct spa_stereo_upmix_runtime *rt = &state->_runtime;
    const int clean_matrix = state->config.profile == SPA_UPMIX_PROFILE_CLEAR_512;
    const float db = state->config.scene_rear_floor_db;
    const float flr_ratio = clean_matrix
        ? (db > 0.0f ? expf(-0.2302585093f * (db + 4.0f * (1.0f - state->_tune[kIntenseMix]))) : 0.0f)
        : ((db > 0.0f && state->_tune[kIntenseMix] > 0.0f)
            ? state->_tune[kIntenseMix] * expf(-0.2302585093f * db) : 0.0f);
    float fl, fr, fc, rl, rr, sv, v_canc, v_keep, onset_keep = 1.0f, src_l, src_r, d_l, d_r;
    float pf, pr, ps, gate, need, g_tgt = 0.0f, guard_yield, g_eff, fill_l, fill_r;

    /* Without the vocal posterior (centre_on == 0) the lead voice cannot be kept out;
     * when configured off (the default) or on stock NORMAL, return immediately at zero cost. */
    if (!rt->_scene.centre_on || (flr_ratio <= 0.0f && rt->_floor_gain <= 1.0e-5f)) {
        rt->_floor_gain = 0.0f;
        return;
    }

    fl = spa_upmix_floor_bandpass(o[SPA_STEREO_UPMIX_CHANNEL_L] * (1.0f / 32768.0f), rt->_floor_bp_state[0]);
    fr = spa_upmix_floor_bandpass(o[SPA_STEREO_UPMIX_CHANNEL_R] * (1.0f / 32768.0f), rt->_floor_bp_state[1]);
    fc = spa_upmix_floor_bandpass(o[SPA_STEREO_UPMIX_CHANNEL_C] * (1.0f / 32768.0f), rt->_floor_bp_state[2]);
    rl = spa_upmix_floor_bandpass(o[SPA_STEREO_UPMIX_CHANNEL_LS] * (1.0f / 32768.0f), rt->_floor_bp_state[3]);
    rr = spa_upmix_floor_bandpass(o[SPA_STEREO_UPMIX_CHANNEL_RS] * (1.0f / 32768.0f), rt->_floor_bp_state[4]);

    /* Dual-rate band-limited (220-6000 Hz) onset/density detector on 3 ms ahead dry samples:
     * deep slap-echo cut (0.90) on isolated dry hits, smoothly relaxing to 0.28 / 7.7 ms release
     * on repeated kick/drum patterns so EDM/hip-hop rear fills never pump. */
    if (state->config.scene_dynamics > 0.0f) {
        const float bpl = spa_upmix_floor_bandpass(ahead_l, rt->_floor_det_bp[0]);
        const float bpr = spa_upmix_floor_bandpass(ahead_r, rt->_floor_det_bp[1]);
        const float p = 0.5f * (bpl * bpl + bpr * bpr);
        float activity = 0.0f, hit = 0.0f, d, depth, release;

        rt->_floor_pfast += 0.04f * (p - rt->_floor_pfast);
        rt->_floor_p5    += 0.0042f * (p - rt->_floor_p5);
        rt->_floor_p60   += 0.00035f * (p - rt->_floor_p60);
        if (rt->_floor_p60 > 1.0e-8f) {
            const float inv_p60 = 1.0f / (rt->_floor_p60 + 1.0e-10f);
            activity = spa_upmix_smoothstep(rt->_floor_p5 * inv_p60, 1.41f, 3.16f);
            hit = spa_upmix_smoothstep(rt->_floor_pfast * inv_p60, 12.0f, 20.0f);
        }
        d = spa_upmix_smoothstep(rt->_floor_duty, 0.012f, 0.045f);
        rt->_floor_duty += 0.00005208f * (activity - rt->_floor_duty);
        depth = 0.90f - 0.62f * d;
        release = 0.0013f + 0.0014f * d;
        if (hit >= rt->_floor_onset && hit > 0.0f) {
            rt->_floor_hold = 192u;
        } else if (rt->_floor_hold > 0u) {
            rt->_floor_hold--;
            hit = rt->_floor_onset;
        }
        if (hit > rt->_floor_onset)
            rt->_floor_onset = hit;
        else
            rt->_floor_onset += release * (hit - rt->_floor_onset);
        onset_keep = 1.0f - depth * rt->_floor_onset;
    }
    sv = spa_upmix_smoothstep(rt->_scene.voc_band, 0.55f, 0.82f);
    v_canc = 0.22f * sv;
    v_keep = (1.0f - 0.85f * sv) * onset_keep;
    src_l = v_keep * (fl - v_canc * fc);
    src_r = v_keep * (fr - v_canc * fc);

    d_l = rt->_floor_dl_l[rt->_floor_pos[0]];
    rt->_floor_dl_l[rt->_floor_pos[0]] = spa_upmix_bound(src_l, 4.0f);
    if (++rt->_floor_pos[0] == SPA_FLOOR_DELAY_L) rt->_floor_pos[0] = 0u;
    d_l = spa_upmix_allpass(d_l, rt->_floor_ap1_l, SPA_FLOOR_AP1_L, &rt->_floor_pos[2],  0.60f);
    d_l = spa_upmix_allpass(d_l, rt->_floor_ap2_l, SPA_FLOOR_AP2_L, &rt->_floor_pos[3], -0.55f);

    d_r = rt->_floor_dl_r[rt->_floor_pos[1]];
    rt->_floor_dl_r[rt->_floor_pos[1]] = spa_upmix_bound(-src_r, 4.0f);
    if (++rt->_floor_pos[1] == SPA_FLOOR_DELAY_R) rt->_floor_pos[1] = 0u;
    d_r = spa_upmix_allpass(d_r, rt->_floor_ap1_r, SPA_FLOOR_AP1_R, &rt->_floor_pos[4], -0.60f);
    d_r = spa_upmix_allpass(d_r, rt->_floor_ap2_r, SPA_FLOOR_AP2_R, &rt->_floor_pos[5],  0.55f);

    pf = fl * fl + fr * fr + fc * fc;
    pr = rl * rl + rr * rr;
    ps = d_l * d_l + d_r * d_r;
    rt->_floor_pf += 0.0002083f * (pf - rt->_floor_pf);      /* 100 ms at 48 kHz */
    rt->_floor_pr += 0.0002083f * (pr - rt->_floor_pr);
    rt->_floor_ps += 0.0002083f * (ps - rt->_floor_ps);

    gate = spa_upmix_smoothstep(rt->_floor_pf, 1.0e-5f, 1.0e-4f) *
           spa_upmix_smoothstep(rt->_floor_ps / (rt->_floor_pf + 1.0e-18f), 0.015f, 0.08f);
    need = flr_ratio * gate * rt->_floor_pf - rt->_floor_pr;
    if (need > 0.0f && rt->_floor_ps > 1.0e-12f) {
        g_tgt = need / rt->_floor_ps;
        g_tgt = g_tgt < 1.0f ? sqrtf(g_tgt) : 1.0f;          /* GMAX = 1.0 */
    }
    rt->_floor_gain += (g_tgt > rt->_floor_gain ? 0.0005207f : 0.0000694f) *
                       (g_tgt - rt->_floor_gain);            /* 40 ms up, 300 ms down */

    /* Yield smoothly when cabin_guard is holding reduction (and pre-emptively on clear_512
     * bus-aware headroom demand), and clamp per sample to remaining rear-bus / rail headroom. */
    guard_yield = 1.0f - spa_upmix_smoothstep(rt->_guard_reduction[0] + rt->_guard_reduction[1],
                                              0.01f, 0.12f);
    if (clean_matrix) guard_yield *= rt->_bus_floor_yield;
    g_eff = rt->_floor_gain * guard_yield * 32768.0f;
    if (g_eff <= 0.0f) return;
    fill_l = g_eff * d_l;
    fill_r = g_eff * d_r;
    {
        const float pg = prog_gain > 1.0e-6f ? prog_gain : 1.0f;
        const float ceil_bus = (kCabinSampleLimit - 16.0f) / pg;
        const float abs_l = spa_upmix_absf(o[SPA_STEREO_UPMIX_CHANNEL_L]);
        const float abs_r = spa_upmix_absf(o[SPA_STEREO_UPMIX_CHANNEL_R]);
        const float abs_ls = spa_upmix_absf(o[SPA_STEREO_UPMIX_CHANNEL_LS]);
        const float abs_rs = spa_upmix_absf(o[SPA_STEREO_UPMIX_CHANNEL_RS]);
        const float w_f = clean_matrix ? 0.0f : 0.4750f;
        const float w_r = 1.3390f;
        const float inv_w_r = 1.0f / 1.3390f;
        const float room_l = ceil_bus - (w_f * abs_l + w_r * abs_ls);
        const float room_r = ceil_bus - (w_f * abs_r + w_r * abs_rs);
        const float rail_l = ceil_bus > abs_ls ? ceil_bus - abs_ls : 0.0f;
        const float rail_r = ceil_bus > abs_rs ? ceil_bus - abs_rs : 0.0f;
        float max_l = room_l > 0.0f ? room_l * inv_w_r : 0.0f;
        float max_r = room_r > 0.0f ? room_r * inv_w_r : 0.0f;

        if (max_l > rail_l) max_l = rail_l;
        if (max_r > rail_r) max_r = rail_r;
        fill_l = spa_upmix_bound(fill_l, max_l);
        fill_r = spa_upmix_bound(fill_r, max_r);
    }
    o[SPA_STEREO_UPMIX_CHANNEL_LS] += fill_l;
    o[SPA_STEREO_UPMIX_CHANNEL_RS] += fill_r;
}

/* The MMI levels (OFF / NORMAL / INTENSE):
 * alpha, inst_alpha, duck_depth, side_lp_hz.  NORMAL uses the configured scene;
 * INTENSE uses the full-transfer 12-kHz rear tuning (ex-AGGRESSIVE). */
static const float kUpmixLevels[SPA_UPMIX_LEVEL_COUNT][4] = {
    { 0.0f, 0.0f, 0.25f,  7000.0f },   /* OFF: bypass; tuning unused */
    { 0.7f, 0.9f, 0.25f,  7000.0f },   /* NORMAL: replaced by the config */
    { 1.0f, 1.0f, 0.10f, 12000.0f },   /* INTENSE */
};

void spa_stereo_upmix_set_level(struct spa_stereo_upmix *state, int level)
{
    if (state && level >= 0 && level < SPA_UPMIX_LEVEL_COUNT)
        __atomic_store_n(&state->_level_req, level, __ATOMIC_RELAXED);
}

void spa_stereo_upmix_force_dry(struct spa_stereo_upmix *state)
{
    /* A source change cannot use the music toggle fade: it would feed
     * unrelated audio into SCENE. Waking from full OFF re-arms the DSP
     * while preserving the already negotiated stereo delay. */
    spa_stereo_upmix_set_level(state, SPA_UPMIX_LEVEL_OFF);
    state->_wet = 0.0f;
}

void spa_stereo_upmix_set_height_enabled(struct spa_stereo_upmix *state, int enabled)
{
    if (state)
        __atomic_store_n(&state->_height_req, enabled ? 1 : 0, __ATOMIC_RELAXED);
}

static void spa_upmix_set_tune_target(struct spa_stereo_upmix *state, int level)
{
    const struct scene_config *c = &state->config.scene;
    int k;

    if (level == SPA_UPMIX_LEVEL_NORMAL) {
        state->_tune_target[0] = c->alpha;
        state->_tune_target[1] = c->inst_alpha;
        state->_tune_target[2] = c->duck_depth;
        state->_tune_target[3] = c->side_lp_hz;
        state->_tune_target[4] = c->front_keep_db;
        state->_tune_target[5] = c->wide_pair_alpha;
        state->_tune_target[6] = c->surround;
        state->_tune_target[7] = state->config.scene_dynamics * kDynNormalShare;
        state->_tune_target[8] = state->_tune_target[7];
        state->_tune_target[kIntenseMix] = 0.0f;
        state->_tune_target[10] = 1.0f;
        state->_tune_target[11] = 0.0f;
        state->_tune_target[12] = 0.0f;
        state->_tune_target[13] = 0.0f;
    } else if (level == SPA_UPMIX_LEVEL_INTENSE) {
        for (k = 0; k < 4; k++) state->_tune_target[k] = kUpmixLevels[level][k];
        state->_tune_target[4] = c->front_keep_db > 0.0f ? 4.5f : 0.0f;
        state->_tune_target[5] = c->wide_pair ? 0.55f : c->wide_pair_alpha;
        state->_tune_target[6] = 0.85f;
        state->_tune_target[7] = state->config.scene_dynamics;
        state->_tune_target[8] = 0.0f;      /* the rear keeps its own attacks: a part that lives there is placed by them */
        state->_tune_target[10] = 0.0f;     /* nor does it close in a quiet passage: the swell only opens */
        state->_tune_target[kIntenseMix] = 1.0f;
        state->_tune_target[11] = state->config.scene_front_side_keep;
        state->_tune_target[12] = 1.0f;
        state->_tune_target[13] = state->config.scene_place_commit;
    }
}

/* the level's tuning target; OFF keeps the current one running under the fade-out */
static void spa_upmix_apply_level(struct spa_stereo_upmix *state)
{
    const int prev = state->_level_applied;
    const int level = __atomic_load_n(&state->_level_req, __ATOMIC_RELAXED);
    int woke_from_off;
    int k;

    if (level < 0 || level >= SPA_UPMIX_LEVEL_COUNT || level == prev) return;
    woke_from_off = (prev == SPA_UPMIX_LEVEL_OFF && state->_wet == 0.0f);
    state->_level_applied = level;
    if (level == SPA_UPMIX_LEVEL_OFF) return;
    if (woke_from_off) {
        /* Waking from full OFF bypass: reset runtime DSP and re-prime
         * engine/FIFO/mask generation without losing the dry alignment ring. */
        spa_upmix_reset_runtime_dsp(&state->_runtime);
        (void)spa_scene_arm(state, 0, 1);
    }
    for (k = 0; k < SPA_UPMIX_TUNE_SLOTS; k++) state->_tune_from[k] = state->_tune[k];
    state->_tune_t = 0.0f;
    spa_upmix_set_tune_target(state, level);
    if (woke_from_off) spa_upmix_glide_tuning(state, 0, 1);
}

/* the tuning from where it was toward the level's target, linear over SPA_UPMIX_LEVEL_FADE_MS
 * in this block's frames (all the knobs arrive together); land = jump to the target */
static void spa_upmix_glide_tuning(struct spa_stereo_upmix *state, size_t frames, int land)
{
    float *cur = state->_tune;
    float t;
    int k;

    if (state->_tune_t >= 1.0f && !land) return;
    t = land ? 1.0f : state->_tune_t + (float)frames * 1000.0f /
                                        ((float)SPA_UPMIX_LEVEL_FADE_MS * (float)SCENE_SR);
    if (t > 1.0f) t = 1.0f;
    state->_tune_t = t;
    for (k = 0; k < SPA_UPMIX_TUNE_SLOTS; k++)
        cur[k] = t >= 1.0f ? state->_tune_target[k]
                           : state->_tune_from[k] + (state->_tune_target[k] - state->_tune_from[k]) * t;
    scene_engine_set_tuning(&state->_runtime._scene, cur[0], cur[1], cur[2], cur[3]);
    state->_runtime._scene.cfg.front_keep_db = cur[4];
    state->_runtime._scene.cfg.wide_pair_alpha = cur[5];
    state->_runtime._scene.cfg.surround = cur[6];
    state->_runtime._scene.match_return_sound = cur[kIntenseMix] > 0.5f;
    state->_runtime._scene.front_side_keep = cur[11];
    state->_runtime._scene.amb_uncold = cur[12];
    state->_runtime._scene.place_commit = cur[13];
    /* Nominal clear_512 8ch height gain stays active during UpMix; live mute uses the post-FIFO ramp. */
    state->_runtime._scene.height_gain =
        (state->config.profile == SPA_UPMIX_PROFILE_CLEAR_512 &&
         state->config.output_channels == SPA_STEREO_UPMIX_MAX_OUTPUT_CHANNELS)
        ? (0.65f + 0.20f * cur[kIntenseMix]) : 0.0f;
}

/* The net's bass (post[2]) and drum-core (post[1]) posteriors -> the LFE V2
 * confidences (spec §18 item 4).  The retired Universal renderer fed it q6d's
 * bass/drum posteriors of its three lowest bands (0..125 Hz) weighted by the
 * bands' slow energy, smoothed per 128-frame hop with 0.30 attack / 0.06
 * release and delayed to its front (hssr_dsp.c at tag
 * upmix-universal-last-2026-10-09).  The
 * closest equivalent here: the posteriors of the 512-point bins 0..1
 * (0..141 Hz) weighted by the control's fine-spectrum energy of each bin's
 * 93.75-Hz band, the same constants over the control's four hops
 * (1 - 0.70^4, 1 - 0.94^4), held for the control's 512 frames.  The control's
 * 2048-frame window ends 256 frames past the boundary and the output frames it
 * steers start 1024 frames behind it, so its centre sits at the start of those
 * frames: no extra delay line.  The raw pair comes from
 * spa_scene_mask_lfe_posteriors() (scene_mask_worker.h: the same arithmetic on
 * the audio thread's net and on the worker's). */
static void spa_scene_lfe_smooth(struct spa_stereo_upmix_runtime *rt, float bass, float drum)
{
    float alpha;

    alpha = bass > rt->_scene_lfe_bass ? 0.7599f : 0.2193f;
    rt->_scene_lfe_bass += alpha * (bass - rt->_scene_lfe_bass);
    alpha = drum > rt->_scene_lfe_drum ? 0.7599f : 0.2193f;
    rt->_scene_lfe_drum += alpha * (drum - rt->_scene_lfe_drum);
}

/* SCENE mask control boundary: 512 frames are in the accumulator.  Without a
 * provider the net runs here and its row is installed now (the Python's
 * timing).  With a provider the newest row the worker finished is installed
 * first, then these 512 frames are handed over: the worker's row for them
 * arrives at a later boundary (scene_mask_worker.h).  Returns the installed
 * row's elig/prot (NULL while priming or when the worker has nothing new). */
static void spa_scene_mask_boundary(struct spa_stereo_upmix *state,
                                    const float **elig, const float **prot)
{
    struct spa_stereo_upmix_runtime *rt = &state->_runtime;
    const struct spa_scene_mask_provider *provider = state->config.scene_mask_provider;
    const int clean_matrix = state->config.profile == SPA_UPMIX_PROFILE_CLEAR_512;
    const float *voc = NULL, *voc_split = NULL;
    int probe_fresh = 0;
    float bass, drum;

    *elig = *prot = NULL;
    if (provider) {
        if (rt->_scene_mask_dsp_only_rem > 0u) {
            /* Cooldown: stop submitting jobs to truly relieve worker CPU load, drain any
             * stale mailbox slots, and re-arm a clean generation with mask_conf=0 at expiry. */
            (void)provider->receive(provider->context, rt->_scene_mask_generation,
                                    &rt->_scene_mask_row);
            rt->_scene.mask_conf = 0.0f;
            scene_engine_clear_vocal_probe(&rt->_scene);
            spa_scene_lfe_smooth(rt, 0.0f, 0.0f);
            if (--rt->_scene_mask_dsp_only_rem == 0u)
                spa_scene_new_mask_stream_conf(state, 0.0f);
            return;
        }
        {
            int got_row;
            rt->_scene_mask_row.has_trunk_voc = 0u;
            got_row = provider->receive(provider->context, rt->_scene_mask_generation,
                                        &rt->_scene_mask_row);
            uint32_t row_late = 0u;
            int32_t seq_newer = 0;
            int submitted;

            if (got_row) {
                const uint32_t rseq = rt->_scene_mask_row.sequence;
                const uint32_t cur_seq = rt->_scene_mask_sequence;
                const int32_t behind = (cur_seq != 0u && rseq != 0u)
                    ? spa_smw_seq_diff(cur_seq, rseq) : -1;
                const int32_t newer = rt->_scene_mask_last_row_seq == 0u
                    ? 1 : spa_smw_seq_diff(rseq, rt->_scene_mask_last_row_seq);
                if (rseq == 0u || cur_seq == 0u || behind < 0 || behind > 3 || newer <= 0) {
                    got_row = 0; /* reject future, duplicate, out-of-order or >3-control obsolete rows */
                } else {
                    row_late = (uint32_t)behind;
                    seq_newer = newer;
                }
            }
            if (got_row) {
                const uint32_t eff_late = row_late > 1u ? row_late - 1u : 0u;
                float ceil_conf = 1.0f - (float)eff_late * (1.0f / 3.0f);
                if (ceil_conf < 0.0f) ceil_conf = 0.0f;
                rt->_scene_mask_last_row_seq = rt->_scene_mask_row.sequence;
                rt->_scene_mask_age = row_late;
                if (rt->_scene.mask_conf < ceil_conf) {
                    rt->_scene.mask_conf += 0.10117477f * (ceil_conf - rt->_scene.mask_conf);
                    if (ceil_conf >= 1.0f && rt->_scene.mask_conf > 0.999f)
                        rt->_scene.mask_conf = 1.0f;
                } else {
                    rt->_scene.mask_conf = ceil_conf;
                }
                *elig = rt->_scene_mask_row.elig;
                *prot = rt->_scene_mask_row.prot;
                if (clean_matrix && rt->_scene_mask_row.has_trunk_voc) {
                    int i;
                    voc = rt->_scene_mask_row.trunk_voc;
                    voc_split = rt->_scene_mask_row.voc;
                    probe_fresh = (row_late == 0u && seq_newer == 1 && rt->_scene.mask_conf >= 1.0f);
                    for (i = 0; i < SMASK_BINS; i++) {
                        rt->_scene_voc_other[i] = rt->_scene_mask_row.other[i];
                        rt->_scene_voc_own[i] = rt->_scene_mask_row.trunk_own[i];
                    }
                } else {
                    int i;
                    voc = rt->_scene_mask_row.voc;
                    for (i = 0; i < SMASK_BINS; i++) {
                        rt->_scene_voc_other[i] = rt->_scene_mask_row.other[i];
                        rt->_scene_voc_own[i] = rt->_scene_mask_row.own[i];
                    }
                }
                spa_scene_lfe_smooth(rt, rt->_scene_mask_row.lfe_bass, rt->_scene_mask_row.lfe_drum);
            } else {
                scene_engine_clear_vocal_probe(&rt->_scene);
                if (rt->_scene_mask_primed_cnt >= 4u) {
                    uint32_t late;
                    float kappa;
                    if (rt->_scene_mask_age < 16u) rt->_scene_mask_age++;
                    late = rt->_scene_mask_age > 1u ? rt->_scene_mask_age - 1u : 0u;
                    kappa = 1.0f - (float)late * (1.0f / 3.0f);
                    if (kappa < 0.0f) kappa = 0.0f;
                    /* Never raise confidence on a missed row during recovery. */
                    if (kappa < rt->_scene.mask_conf)
                        rt->_scene.mask_conf = kappa;
                    spa_scene_lfe_smooth(rt, 0.0f, 0.0f);
                }
            }
            if (!++rt->_scene_mask_sequence) rt->_scene_mask_sequence = 1u;
            if (rt->_scene_mask_primed_cnt < 8u) rt->_scene_mask_primed_cnt++;
            /* refused when the worker is behind: these frames are skipped, never waited for */
            submitted = provider->submit(provider->context, rt->_scene_mask_generation,
                                         rt->_scene_mask_sequence, rt->_scene_mask_acc);
            {
                uint32_t win = ((rt->_scene_mask_busy_win << 1) & 0xFFu) | (submitted ? 0u : 1u);
                uint32_t misses = 0u, bits = win;
                rt->_scene_mask_busy_win = win;
                while (bits) { misses += bits & 1u; bits >>= 1; }
                if (misses >= 3u) {
                    rt->_scene_mask_overload_trips++;
                    /* Fence in-flight work immediately and enter 94-control (~1 s) DSP-only cooldown. */
                    spa_scene_new_mask_stream_conf(state, 0.0f);
                    scene_engine_clear_vocal_probe(&rt->_scene);
                    rt->_scene_mask_dsp_only_rem = 94u;
                    *elig = *prot = NULL;
                }
            }
        }
    } else {
        struct scene_voc *split = state->config.scene_voc;
        if (split) {
            if (!scene_voc_control(split, rt->_scene_mask_acc, rt->_scene_vocnet_row)) return;
        } else if (!scene_mask_control(&rt->_scene_mask, rt->_scene_mask_acc, NULL, NULL)) return;
        *elig = split ? split->elig : rt->_scene_mask.elig;
        *prot = split ? split->prot : rt->_scene_mask.prot;
        if (split && clean_matrix) {
            int i;
            voc = split->trunk_voc;
            voc_split = rt->_scene_vocnet_row;
            probe_fresh = (rt->_scene.mask_conf >= 1.0f);
            for (i = 0; i < SMASK_BINS; i++) {
                rt->_scene_voc_other[i] = split->post[3][i];
                rt->_scene_voc_own[i] = split->trunk_voc[i] + split->post[1][i] + split->post[2][i] + split->post[3][i];
            }
        } else {
            int i;
            voc = split ? rt->_scene_vocnet_row : rt->_scene_mask.post[0];
            for (i = 0; i < SMASK_BINS; i++) {
                rt->_scene_voc_other[i] = split ? split->post[3][i] : rt->_scene_mask.post[3][i];
                rt->_scene_voc_own[i] = split ? voc[i] + split->post[1][i] + split->post[2][i] + split->post[3][i] :
                    voc[i] + rt->_scene_mask.post[1][i] + rt->_scene_mask.post[2][i] + rt->_scene_mask.post[3][i];
            }
        }
        if (split) { bass = split->lfe_bass; drum = split->lfe_drum; }
        else spa_scene_mask_lfe_posteriors(&rt->_scene_mask, &bass, &drum);
        spa_scene_lfe_smooth(rt, bass, drum);
    }
    if (*elig) {
        scene_engine_set_mask(&rt->_scene, *elig, *prot, SMASK_BINS);
        scene_engine_set_vocal(&rt->_scene, voc, rt->_scene_voc_other, rt->_scene_voc_own, SMASK_BINS,
                               state->config.scene_centre);
        if (voc_split)
            scene_engine_set_vocal_split(&rt->_scene, voc_split, SMASK_BINS, probe_fresh);
        else
            scene_engine_set_vocal_split(&rt->_scene, NULL, 0, 0);
    }
}

/* SCENE: staged S32-scaled stereo -> float -> engine -> FIFO (primed with the
 * latency of zeros, so a pop of `frames` is never short) -> S16 or S32 PCM6 with
 * the LFE V2 assist, the front headroom, the programme gain and the cabin
 * guard.  The engine's float output is L R C 0 Ls Rs at unity scale. */
enum {
    SPA_UPMIX_FMT_S16 = 0,
    SPA_UPMIX_FMT_S32 = 1,
    SPA_UPMIX_FMT_F32 = 2
};

static inline float spa_upmix_finite_gain(const float *gain, size_t frame)
{
    if (!gain) return 1.0f;
    {
        const float g = gain[frame];
        return (g == g && g <= 1.0e6f && g >= -1.0e6f) ? g : 0.0f;
    }
}

static size_t spa_upmix_fmt_size(int fmt)
{
    return fmt == SPA_UPMIX_FMT_S16 ? sizeof(int16_t) : sizeof(int32_t);
}

static void spa_scene_process_span(struct spa_stereo_upmix *state,
                                   const float *in_buf, const float *mask_buf,
                                   const float *gain, size_t frames,
                                   void *pcm6, int out_fmt,
                                   float target, float step, int ht_req)
{
    struct spa_stereo_upmix_runtime *rt = &state->_runtime;
    const size_t channels = state->config.output_channels;
    const int clean_matrix = state->config.profile == SPA_UPMIX_PROFILE_CLEAR_512;
    size_t i, frame, pop, done = 0;

    if (clean_matrix) {
        rt->_tx_trim = 1.0f - rt->_bus_tx;
        rt->_scene.tx_scale = rt->_bus_tx;
        rt->_centre_trim = 0.0f;
        rt->_centre_quiet = 0.0f;
        rt->_scene.centre_scale = 1.0f;
    }

    /* The push is split on the mask cadence (SPA_SCENE_MASK_PREFILL_FRAMES in
     * the header): whenever 512 frames have accumulated the net runs on them
     * and its row is installed before the next frame is pushed, so it applies
     * to the frames 2r, 2r+1 of the Python indexing.  Without a net the block
     * goes in whole (spatial only, no row ever installed). */
    while (done < frames) {
        const float *in = in_buf + done * SPA_STEREO_UPMIX_INPUT_CHANNELS;
        size_t n = frames - done;

        if (rt->_scene_mask_on) {
            size_t room = SCENE_MASK_HOP - rt->_scene_mask_fill;

            if (n > room) n = room;
            memcpy(rt->_scene_mask_acc +
                   rt->_scene_mask_fill * SPA_STEREO_UPMIX_INPUT_CHANNELS,
                   mask_buf + done * SPA_STEREO_UPMIX_INPUT_CHANNELS,
                   n * SPA_STEREO_UPMIX_INPUT_CHANNELS * sizeof(float));
            rt->_scene_mask_fill += (uint32_t)n;
        }
        rt->_scene_fifo_count += (uint32_t)scene_engine_push_ex(
            &rt->_scene, in, n,
            rt->_scene_fifo + rt->_scene_fifo_count * channels,
            SPA_SCENE_FIFO_FRAMES - rt->_scene_fifo_count,
            (unsigned)channels);
        rt->_scene_pushed += n;
        done += n;
        if (rt->_scene_mask_on && rt->_scene_mask_fill == SCENE_MASK_HOP) {
            const float *elig, *prot;

            rt->_scene_mask_fill = 0;
            spa_scene_mask_boundary(state, &elig, &prot);
#ifdef SPA_STEREO_UPMIX_TESTING
            if (spa_stereo_upmix_test_scene_mask_observer)
                spa_stereo_upmix_test_scene_mask_observer(rt->_scene_pushed, elig, prot);
#endif
        }
    }
    pop = rt->_scene_fifo_count < frames ? rt->_scene_fifo_count : frames;

    for (frame = 0; frame < frames; frame++) {
        const float *in = rt->_scene_fifo + frame * channels;
        float *dry = rt->_dry_ring + rt->_dry_pos * SPA_STEREO_UPMIX_INPUT_CHANNELS;
        const float dry_l = dry[0], dry_r = dry[1];
        /* S16-scaled and unclamped until the guard: one rounding, at the end */
        float o[SPA_STEREO_UPMIX_MAX_OUTPUT_CHANNELS] = {
            0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f
        };
        const float front_gain = (float)state->config.front_gain_q15 * (1.0f / 32768.0f);
        float sub_lr = 0.0f;
        float w, g;

        /* the input SPA_SCENE_LATENCY_FRAMES ago: aligned with this output frame */
        dry[0] = in_buf[frame * SPA_STEREO_UPMIX_INPUT_CHANNELS];
        dry[1] = in_buf[frame * SPA_STEREO_UPMIX_INPUT_CHANNELS + 1];
        if (++rt->_dry_pos == SPA_SCENE_LATENCY_FRAMES) rt->_dry_pos = 0;
        if (channels == SPA_STEREO_UPMIX_MAX_OUTPUT_CHANNELS && clean_matrix) {
            if (ht_req) {
                if (rt->_ht_ramp < SPA_HEIGHT_RAMP_FRAMES) rt->_ht_ramp++;
            } else {
                if (rt->_ht_ramp > 0u) rt->_ht_ramp--;
            }
        }
        {
            const float *ahead_dyn = rt->_dry_ring + SPA_STEREO_UPMIX_INPUT_CHANNELS *
                ((rt->_dry_pos + SPA_DYN_LOOKAHEAD) % SPA_SCENE_LATENCY_FRAMES);
            const float ahead_l = ahead_dyn[0], ahead_r = ahead_dyn[1];

            if (frame < pop) {
                float rear_gain = 1.0f;

                if (state->config.scene_dynamics > 0.0f) {
                    /* _dry_pos is now the oldest entry (this output frame); the
                     * input k frames ahead of it sits k further on */
                    rear_gain = spa_upmix_rear_dynamics(state, ahead_l, ahead_r);
                }
                o[SPA_STEREO_UPMIX_CHANNEL_L] = in[0] * 32768.0f;
                o[SPA_STEREO_UPMIX_CHANNEL_R] = in[1] * 32768.0f;
                o[SPA_STEREO_UPMIX_CHANNEL_C] = in[2] * 32768.0f;
                o[SPA_STEREO_UPMIX_CHANNEL_LS] = in[4] * rear_gain * 32768.0f;
                o[SPA_STEREO_UPMIX_CHANNEL_RS] = in[5] * rear_gain * 32768.0f;
                if (channels == SPA_STEREO_UPMIX_MAX_OUTPUT_CHANNELS) {
                    float ht_t = 1.0f;
                    if (state->config.scene_dynamics > 0.0f) {
                        const float swell = rt->_dyn_swell > 0.0f ? rt->_dyn_swell : 1.0f;
                        ht_t = swell * (1.0f + 0.5f * state->_tune[7] * kDynTailLift * rt->_dyn_tail);
                    }
                    rt->_ht_smooth += 0.0042f * (ht_t - rt->_ht_smooth);
                    {
                        const float ht_g = rt->_ht_smooth * spa_upmix_height_ramp_gain(rt->_ht_ramp) * 32768.0f;
                        o[SPA_STEREO_UPMIX_CHANNEL_TFL] = in[6] * ht_g;
                        o[SPA_STEREO_UPMIX_CHANNEL_TFR] = in[7] * ht_g;
                    }
                }
            }
            /* Level steering from the net's bass/drum posteriors (0/0 = from the
             * front alone until the net's first control, or without a net). */
            if (state->config.lfe_enabled) {
                /* _dry_pos is now the oldest entry (the input 1024 frames ago, this
                 * output frame); the one written k frames ago sits k behind it */
                const float *ahead = rt->_dry_ring + SPA_STEREO_UPMIX_INPUT_CHANNELS *
                    ((rt->_dry_pos + SPA_UPMIX_LFE_LOOKAHEAD) % SPA_SCENE_LATENCY_FRAMES);

                o[SPA_STEREO_UPMIX_CHANNEL_LFE] = (float)state->config.lfe_gain_q15 *
                    spa_upmix_lfe_normalized(state, &o[SPA_STEREO_UPMIX_CHANNEL_L],
                                             &o[SPA_STEREO_UPMIX_CHANNEL_R], ahead[0], ahead[1],
                                             rt->_scene_lfe_bass, rt->_scene_lfe_drum);
                sub_lr = 0.398107171f * rt->_lfe_bus_lr * front_gain;
            }
            o[SPA_STEREO_UPMIX_CHANNEL_L] *= front_gain;
            o[SPA_STEREO_UPMIX_CHANNEL_R] *= front_gain;
            o[SPA_STEREO_UPMIX_CHANNEL_C] *= front_gain;
            const float g_frame = spa_upmix_finite_gain(gain, frame);
            if (frame < pop)
                spa_upmix_rear_floor(state, o, g_frame, ahead_l, ahead_r);
            spa_upmix_treble_shelf(state, o);
            w = state->_wet;
            if (w != target) {
                w = target > w ? (w + step < target ? w + step : target) : (w - step > target ? w - step : target);
                state->_wet = w;
            }
            if (w < 1.0f) {
                /* level fade: ease in/out between the scene and the plain stereo */
                g = w * w * (3.0f - 2.0f * w);
                for (i = 0; i < channels; i++) o[i] *= g;
                o[SPA_STEREO_UPMIX_CHANNEL_L] += (1.0f - g) * (dry_l * 32768.0f);
                o[SPA_STEREO_UPMIX_CHANNEL_R] += (1.0f - g) * (dry_r * 32768.0f);
                if (state->config.lfe_enabled)
                    sub_lr = 0.398107171f * rt->_lfe_bus_lr * (g * front_gain + (1.0f - g));
            }
            if (gain && g_frame != 1.0f) {
                for (i = 0; i < channels; i++) o[i] *= g_frame;
                sub_lr *= g_frame;
            }
            if (clean_matrix && frame < pop) {
                /* Per-256-sample-hop pre-held rear bus peak estimator (clear_512 rear rows have
                 * F_b == 0, max weight 1.3390).  Compute unclamped full-request feasibility
                 * r_full = (peak > 32267 * _bus_tx) ? (32267 * _bus_tx / peak) : 1.0f so quiet
                 * passages always vote unity and recover cleanly with zero cyclic rebound. */
                const float als = spa_upmix_absf(o[SPA_STEREO_UPMIX_CHANNEL_LS]);
                const float ars = spa_upmix_absf(o[SPA_STEREO_UPMIX_CHANNEL_RS]);
                const float r_drive = 1.3390f * (als > ars ? als : ars);
                if (r_drive > rt->_bus_hop_peak) rt->_bus_hop_peak = r_drive;
                if (++rt->_bus_tick >= 256u) {
                    const float peak = rt->_bus_hop_peak;
                    const float thresh = 32267.0f * rt->_bus_tx;
                    float r_full = (peak > thresh) ? (thresh / peak) : 1.0f;
                    uint32_t bin, target_cnt, acc = 0u, b;
                    float r_p05 = 1.0f, r_tgt, alpha;
                    rt->_bus_tick = 0u;
                    rt->_bus_hop_peak = 0.0f;
                    if (r_full > 1.0f) r_full = 1.0f;
                    bin = (uint32_t)(r_full * 63.0f);
                    if (bin > 63u) bin = 63u;
                    if (rt->_bus_r_hist[bin] < UINT16_MAX) rt->_bus_r_hist[bin]++;
                    rt->_bus_r_count++;
                    target_cnt = rt->_bus_r_count / 50u; /* 2nd percentile of 5.3 ms hop peaks (~4 hits/s) */
                    for (b = 0u; b < 64u; b++) {
                        acc += rt->_bus_r_hist[b];
                        if (acc > target_cnt) {
                            r_p05 = (b == 63u) ? 1.0f : ((float)b + 0.5f) * (1.0f / 63.0f);
                            break;
                        }
                    }
                    rt->_bus_floor_yield = spa_upmix_smoothstep(r_p05, 0.80f, 0.96f);
                    r_tgt = spa_upmix_clampf(r_p05 / 0.97162795f, 0.50f, 1.0f);
                    alpha = r_tgt < rt->_bus_tx ? 0.01762069f : 0.00531915f; /* ~0.3 s down, ~1.0 s up */
                    rt->_bus_tx += alpha * (r_tgt - rt->_bus_tx);
                    rt->_tx_trim = 1.0f - rt->_bus_tx;
                    rt->_scene.tx_scale = rt->_bus_tx;
                    if (rt->_bus_r_count >= 188u) { /* ~1.0 s sliding window */
                        uint32_t sum = 0u;
                        for (b = 0u; b < 64u; b++) {
                            rt->_bus_r_hist[b] >>= 1;
                            sum += rt->_bus_r_hist[b];
                        }
                        rt->_bus_r_count = sum;
                    }
                }
            }
        }
        if (out_fmt == SPA_UPMIX_FMT_F32) {
            float *output = (float *)pcm6 + frame * channels;
            spa_upmix_cabin_guard(o, state->config.lfe_enabled,
                                  sub_lr, rt->_guard_reduction, 0, clean_matrix);
            if (channels == SPA_STEREO_UPMIX_MAX_OUTPUT_CHANNELS)
                spa_upmix_height_guard(o + SPA_STEREO_UPMIX_CHANNEL_TFL,
                                       &rt->_guard_reduction[5], 0);
            for (i = 0; i < channels; i++) output[i] = o[i] * (1.0f / 32768.0f);
        } else if (out_fmt == SPA_UPMIX_FMT_S32) {
            int32_t *output = (int32_t *)pcm6 + frame * channels;
            spa_upmix_cabin_guard(o, state->config.lfe_enabled,
                                  sub_lr, rt->_guard_reduction, 0, clean_matrix);
            if (channels == SPA_STEREO_UPMIX_MAX_OUTPUT_CHANNELS)
                spa_upmix_height_guard(o + SPA_STEREO_UPMIX_CHANNEL_TFL,
                                       &rt->_guard_reduction[5], 0);
            for (i = 0; i < channels; i++) output[i] = spa_upmix_float_to_s32(o[i]);
        } else {
            int16_t *output = (int16_t *)pcm6 + frame * channels;
            /* whole S16 units, still unclamped: the guard's bus bound is exact on those */
            for (i = 0; i < channels; i++) o[i] = rintf(o[i]);
            spa_upmix_cabin_guard(o, state->config.lfe_enabled,
                                  sub_lr, rt->_guard_reduction, 1, clean_matrix);
            if (channels == SPA_STEREO_UPMIX_MAX_OUTPUT_CHANNELS)
                spa_upmix_height_guard(o + SPA_STEREO_UPMIX_CHANNEL_TFL,
                                       &rt->_guard_reduction[5], 1);
            for (i = 0; i < channels; i++) output[i] = spa_upmix_float_to_s16(o[i]);
        }
    }
    rt->_scene_fifo_count -= (uint32_t)pop;
    if (rt->_scene_fifo_count > 0u) {
        memmove(rt->_scene_fifo, rt->_scene_fifo + pop * channels,
                rt->_scene_fifo_count * channels * sizeof(float));
    }
}

static void spa_scene_process(struct spa_stereo_upmix *state, size_t frames,
                              void *pcm6, int out_fmt, const float *gain)
{
    struct spa_stereo_upmix_runtime *rt = &state->_runtime;
    const size_t channels = state->config.output_channels;
    const int clean_matrix = state->config.profile == SPA_UPMIX_PROFILE_CLEAR_512;
    size_t i, frame;
    const float target = state->_level_applied != SPA_UPMIX_LEVEL_OFF ? 1.0f : 0.0f;
    const float step = 1000.0f / ((float)SPA_UPMIX_LEVEL_FADE_MS * (float)SCENE_SR);
    const float *mask_in = state->_scene_input_scratch;
    const uint32_t look = state->config.scene_lookahead * SCENE_MASK_HOP * SPA_STEREO_UPMIX_INPUT_CHANNELS;

    if (look) {
        /* Look-ahead (stereo_upmix.h scene_lookahead): the block as it arrived stays for the mask nets, and
         * everything below gets the input of `look` samples ago in its place.  At every level, OFF included,
         * so a level change never jumps in time. */
        float *x = state->_scene_input_scratch;

        memcpy(state->_scene_mask_scratch, x, frames * SPA_STEREO_UPMIX_INPUT_CHANNELS * sizeof(float));
        mask_in = state->_scene_mask_scratch;
        for (frame = 0; frame < frames; frame++) {
            const uint32_t gp = rt->_look_pos / SPA_STEREO_UPMIX_INPUT_CHANNELS;
            state->_scene_gain_scratch[frame] = rt->_look_gain_ring[gp];
            rt->_look_gain_ring[gp] = spa_upmix_finite_gain(gain, frame);
            for (i = 0; i < SPA_STEREO_UPMIX_INPUT_CHANNELS; i++) {
                const size_t at = frame * SPA_STEREO_UPMIX_INPUT_CHANNELS + i;
                const float late = rt->_look_ring[rt->_look_pos];
                rt->_look_ring[rt->_look_pos] = x[at];
                x[at] = late;
                if (++rt->_look_pos == look) rt->_look_pos = 0;
            }
        }
        /* Preserve the existing output-gain timeline under the same added
         * delay as PCM; SoundCheck changes must not run D controls ahead. */
        gain = state->_scene_gain_scratch;
    }

    if (state->_wet == 0.0f && target == 0.0f) {
        /* Full OFF bypass after fade-out: skip STFT and mask worker (0% DSP CPU),
         * maintaining only the SPA_SCENE_LATENCY_FRAMES dry alignment ring. */
        for (frame = 0; frame < frames; frame++) {
            float *dry = rt->_dry_ring + rt->_dry_pos * SPA_STEREO_UPMIX_INPUT_CHANNELS;
            const float dry_l = dry[0], dry_r = dry[1];
            const float g_frame = spa_upmix_finite_gain(gain, frame);

            dry[0] = state->_scene_input_scratch[frame * SPA_STEREO_UPMIX_INPUT_CHANNELS];
            dry[1] = state->_scene_input_scratch[frame * SPA_STEREO_UPMIX_INPUT_CHANNELS + 1];
            if (++rt->_dry_pos == SPA_SCENE_LATENCY_FRAMES) rt->_dry_pos = 0;
            if (out_fmt != SPA_UPMIX_FMT_S16) {
                float o[SPA_STEREO_UPMIX_MAX_OUTPUT_CHANNELS] = {
                    dry_l * 32768.0f * g_frame,
                    dry_r * 32768.0f * g_frame,
                    0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f
                };
                /* plain stereo cannot overflow a bus, except > 0 dBFS float peaks:
                 * stateless guard bounds them if SoundCheck was unity/positive */
                spa_upmix_cabin_guard(o, state->config.lfe_enabled,
                                      0.0f, NULL, 0, clean_matrix);
                if (out_fmt == SPA_UPMIX_FMT_F32) {
                    float *output = (float *)pcm6 + frame * channels;
                    for (i = 0; i < channels; i++) output[i] = o[i] * (1.0f / 32768.0f);
                } else {
                    int32_t *output = (int32_t *)pcm6 + frame * channels;
                    for (i = 0; i < channels; i++) output[i] = spa_upmix_float_to_s32(o[i]);
                }
            } else {
                int16_t *output = (int16_t *)pcm6 + frame * channels;
                const float dry_l_s16 = dry_l * 32768.0f;
                const float dry_r_s16 = dry_r * 32768.0f;
                const int16_t dry_l16 = dry_l_s16 <= -32768.0f ? -32768 : spa_upmix_float_to_s16(dry_l_s16);
                const int16_t dry_r16 = dry_r_s16 <= -32768.0f ? -32768 : spa_upmix_float_to_s16(dry_r_s16);
                output[SPA_STEREO_UPMIX_CHANNEL_L] = gain && g_frame != 1.0f
                    ? spa_upmix_float_to_s16(g_frame * (float)dry_l16) : dry_l16;
                output[SPA_STEREO_UPMIX_CHANNEL_R] = gain && g_frame != 1.0f
                    ? spa_upmix_float_to_s16(g_frame * (float)dry_r16) : dry_r16;
                for (i = 2; i < channels; i++) output[i] = 0;
                /* plain stereo cannot overflow a bus: stateless, nothing to hold */
                spa_upmix_cabin_guard_s16(output, state->config.lfe_enabled, NULL, clean_matrix);
            }
        }
        return;
    }

#ifndef SPA_UPMIX_TRIM_ALLOW
#define SPA_UPMIX_TRIM_ALLOW 0.30f   /* the guard keeps what it takes up to here (3 dB at the peaks) */
#endif
#ifndef SPA_UPMIX_CTRIM_ALLOW
#define SPA_UPMIX_CTRIM_ALLOW 0.05f  /* the centre trim: the guard keeps up to this much of a bus-2 duck (0.44 dB) */
#endif
#ifndef SPA_UPMIX_CTRIM_QUIET_S
#define SPA_UPMIX_CTRIM_QUIET_S 10.0f /* the centre trim: bus 2 must ask nothing this long before the move is given back */
#endif
    /* Rear & centre trim (stock_51 keeps exact develop behavior; clear_512 uses hop-aligned _bus_tx). */
    if (!clean_matrix) {
        const float r = 1.0f - (1.0f - rt->_guard_reduction[0]) * (1.0f - rt->_guard_reduction[1]);
        const float sec = (float)frames / (float)SCENE_SR;
        float tx = 1.0f - rt->_tx_trim;
        const float r2 = rt->_guard_reduction[3];
        float cs = 1.0f - rt->_centre_trim;

        if (r > SPA_UPMIX_TRIM_ALLOW) tx -= spa_upmix_clampf(sec / 0.3f, 0.0f, 1.0f) * tx * (r - SPA_UPMIX_TRIM_ALLOW);
        else tx += spa_upmix_clampf(sec / 3.0f, 0.0f, 1.0f) * (1.0f - tx);
        tx = spa_upmix_clampf(tx, 0.1f, 1.0f);
        rt->_tx_trim = 1.0f - tx;
        rt->_scene.tx_scale = tx;

        if (r2 > 0.0f || rt->_guard_reduction[0] > 0.0f) rt->_centre_quiet = 0.0f;
        else rt->_centre_quiet += sec;
        if (r2 > SPA_UPMIX_CTRIM_ALLOW || (rt->_centre_trim > 0.0f && rt->_centre_quiet < SPA_UPMIX_CTRIM_QUIET_S))
            cs -= spa_upmix_clampf(sec / 0.3f, 0.0f, 1.0f) * cs;
        else if (rt->_centre_quiet >= SPA_UPMIX_CTRIM_QUIET_S)
            cs += spa_upmix_clampf(sec / 3.0f, 0.0f, 1.0f) * (1.0f - cs);
        cs = spa_upmix_clampf(cs, 0.0f, 1.0f);
        rt->_centre_trim = 1.0f - cs;
        rt->_scene.centre_scale = cs;
    }

    /* Snapshot live height toggle once per block; synthesis stays hot on clear_512 8ch and
     * the post-FIFO 20 ms raised-cosine ramp gates the output click-free. */
    const int ht_req = __atomic_load_n(&state->_height_req, __ATOMIC_RELAXED) != 0;
    rt->_scene.height_gain =
        (clean_matrix && channels == SPA_STEREO_UPMIX_MAX_OUTPUT_CHANNELS)
        ? (0.65f + 0.20f * state->_tune[kIntenseMix]) : 0.0f;

    if (!clean_matrix) {
        spa_scene_process_span(state, state->_scene_input_scratch, mask_in, gain,
                               frames, pcm6, out_fmt, target, step, ht_req);
    } else {
        /* Split at exact STFT hop and mask control boundaries so voc_band, LFE posteriors
         * and _bus_tx are 100% block-partition invariant across all block sizes (1..1024). */
        const size_t stride_bytes = channels * spa_upmix_fmt_size(out_fmt);
        size_t off = 0u;
        while (off < frames) {
            size_t rem = frames - off;
            size_t to_hop = (rt->_scene.in_count >= SCENE_NFFT)
                ? 1u : (size_t)(SCENE_NFFT - rt->_scene.in_count);
            size_t chunk = to_hop > 1u ? to_hop - 1u : 1u;
            if (rt->_scene_mask_on) {
                size_t to_mask = SCENE_MASK_HOP - rt->_scene_mask_fill;
                size_t mchunk = to_mask > 1u ? to_mask - 1u : 1u;
                if (mchunk < chunk) chunk = mchunk;
            }
            if (chunk > rem) chunk = rem;
            spa_scene_process_span(
                state,
                state->_scene_input_scratch + off * SPA_STEREO_UPMIX_INPUT_CHANNELS,
                mask_in + off * SPA_STEREO_UPMIX_INPUT_CHANNELS,
                gain ? gain + off : NULL,
                chunk,
                (uint8_t *)pcm6 + off * stride_bytes,
                out_fmt, target, step, ht_req);
            off += chunk;
        }
    }
}

static int spa_upmix_process(struct spa_stereo_upmix *state,
                             const void *pcm2,
                             int in_fmt,
                             size_t frames,
                             void *pcm6,
                             int out_fmt,
                             size_t pcm6_capacity_frames,
                             const float *gain)
{
    size_t input_bytes;
    size_t output_bytes;
    size_t input_samples;
    size_t out_ch;
    size_t i, frame;
    int status;

    if (!state) return SPA_STEREO_UPMIX_ERROR_ARGUMENT;
    if (state->_initialized != SPA_STEREO_UPMIX_MAGIC)
        return SPA_STEREO_UPMIX_ERROR_NOT_INITIALIZED;
    status = spa_upmix_config_valid(&state->config);
    if (status != SPA_STEREO_UPMIX_OK) return status;
    if (frames > SPA_STEREO_UPMIX_MAX_FRAMES)
        return SPA_STEREO_UPMIX_ERROR_BLOCK_TOO_LARGE;
    if (pcm6_capacity_frames < frames)
        return SPA_STEREO_UPMIX_ERROR_OUTPUT_TOO_SMALL;
    if (frames == 0) return SPA_STEREO_UPMIX_OK;
    if (!pcm2 || !pcm6) return SPA_STEREO_UPMIX_ERROR_ARGUMENT;

    out_ch = state->config.output_channels;
    input_samples = frames * SPA_STEREO_UPMIX_INPUT_CHANNELS;
    input_bytes = input_samples * spa_upmix_fmt_size(in_fmt);
    output_bytes = frames * out_ch * spa_upmix_fmt_size(out_fmt);
    if (spa_upmix_ranges_overlap(state, sizeof(*state), pcm2, input_bytes) ||
        spa_upmix_ranges_overlap(state, sizeof(*state), pcm6, output_bytes))
        return SPA_STEREO_UPMIX_ERROR_STATE_OVERLAP;
    if (in_fmt == SPA_UPMIX_FMT_F32) {
        const float *src = (const float *)pcm2;
        for (i = 0; i < input_samples; i++) {
            float v = src[i];
            if (!(v == v && v <= FLT_MAX && v >= -FLT_MAX)) v = 0.0f;
            else if (v > 4.0f) v = 4.0f;
            else if (v < -4.0f) v = -4.0f;
            state->_scene_input_scratch[i] = v;
        }
    } else {
        memcpy(state->_input_scratch, pcm2, input_bytes);
        for (i = 0; i < input_samples; i++)
            state->_scene_input_scratch[i] =
                (float)state->_input_scratch[i] * (1.0f / 32768.0f);
    }

    if (state->config.backend == SPA_STEREO_UPMIX_SCENE) {
        spa_upmix_apply_level(state);
        spa_upmix_glide_tuning(state, frames, 0);
        spa_scene_process(state, frames, pcm6, out_fmt, gain);
        return SPA_STEREO_UPMIX_OK;
    }
    /* OFF: the exact bypass, [L, R, 0, 0, 0, 0(, 0, 0)]. */
    if (out_fmt == SPA_UPMIX_FMT_F32) {
        for (frame = 0; frame < frames; frame++) {
            const float g_frame = spa_upmix_finite_gain(gain, frame);
            float *output = (float *)pcm6 + frame * out_ch;

            output[SPA_STEREO_UPMIX_CHANNEL_L] = state->_scene_input_scratch[frame * 2] * g_frame;
            output[SPA_STEREO_UPMIX_CHANNEL_R] = state->_scene_input_scratch[frame * 2 + 1] * g_frame;
            for (i = 2; i < out_ch; i++) output[i] = 0.0f;
        }
    } else if (out_fmt == SPA_UPMIX_FMT_S32) {
        for (frame = 0; frame < frames; frame++) {
            const float g_frame = spa_upmix_finite_gain(gain, frame);
            const int32_t input_l = (int32_t)((uint32_t)(uint16_t)state->_input_scratch[frame * 2] << 16);
            const int32_t input_r = (int32_t)((uint32_t)(uint16_t)state->_input_scratch[frame * 2 + 1] << 16);
            int32_t *output = (int32_t *)pcm6 + frame * out_ch;

            output[SPA_STEREO_UPMIX_CHANNEL_L] = gain && g_frame != 1.0f
                ? spa_upmix_double_to_s32((double)g_frame * (double)input_l) : input_l;
            output[SPA_STEREO_UPMIX_CHANNEL_R] = gain && g_frame != 1.0f
                ? spa_upmix_double_to_s32((double)g_frame * (double)input_r) : input_r;
            for (i = 2; i < out_ch; i++) output[i] = 0;
        }
    } else {
        for (frame = 0; frame < frames; frame++) {
            const float g_frame = spa_upmix_finite_gain(gain, frame);
            const int16_t input_l = state->_input_scratch[frame * 2];
            const int16_t input_r = state->_input_scratch[frame * 2 + 1];
            int16_t *output = (int16_t *)pcm6 + frame * out_ch;

            output[SPA_STEREO_UPMIX_CHANNEL_L] = gain && g_frame != 1.0f
                ? spa_upmix_float_to_s16(g_frame * (float)input_l) : input_l;
            output[SPA_STEREO_UPMIX_CHANNEL_R] = gain && g_frame != 1.0f
                ? spa_upmix_float_to_s16(g_frame * (float)input_r) : input_r;
            for (i = 2; i < out_ch; i++) output[i] = 0;
        }
    }

    return SPA_STEREO_UPMIX_OK;
}

int spa_stereo_upmix_process_s16(struct spa_stereo_upmix *state,
                                 const int16_t *pcm2, size_t frames,
                                 int16_t *pcm6, size_t pcm6_capacity_frames)
{
    return spa_upmix_process(state, pcm2, SPA_UPMIX_FMT_S16, frames, pcm6, SPA_UPMIX_FMT_S16, pcm6_capacity_frames, NULL);
}

int spa_stereo_upmix_process_gain_s16(struct spa_stereo_upmix *state,
                                      const int16_t *pcm2, size_t frames,
                                      int16_t *pcm6, size_t pcm6_capacity_frames,
                                      const float *frame_gain)
{
    return spa_upmix_process(state, pcm2, SPA_UPMIX_FMT_S16, frames, pcm6, SPA_UPMIX_FMT_S16, pcm6_capacity_frames, frame_gain);
}

int spa_stereo_upmix_process_s16_to_s32(struct spa_stereo_upmix *state,
                                        const int16_t *pcm2, size_t frames,
                                        int32_t *pcm6, size_t pcm6_capacity_frames)
{
    return spa_upmix_process(state, pcm2, SPA_UPMIX_FMT_S16, frames, pcm6, SPA_UPMIX_FMT_S32, pcm6_capacity_frames, NULL);
}

int spa_stereo_upmix_process_gain_f32(struct spa_stereo_upmix *state,
                                      const float *pcm2, size_t frames,
                                      float *pcm6, size_t pcm6_capacity_frames,
                                      const float *frame_gain)
{
    return spa_upmix_process(state, pcm2, SPA_UPMIX_FMT_F32, frames, pcm6, SPA_UPMIX_FMT_F32, pcm6_capacity_frames, frame_gain);
}
