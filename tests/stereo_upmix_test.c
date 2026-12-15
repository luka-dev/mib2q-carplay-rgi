/* Host-side deterministic tests for the stereo upmix: the SCENE PCM2 -> PCM6 renderer,
 * the OFF bypass, the LFE V2 assist and the cabin guard. */

#include "audio/stereo_upmix.h"
#include "audio/native_height.h"
#include "audio/scene_clusters.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    TEST_FRAMES = 8192,
    TEST_CHANNELS = SPA_STEREO_UPMIX_OUTPUT_CHANNELS
};

static int16_t g_input[TEST_FRAMES * SPA_STEREO_UPMIX_INPUT_CHANNELS];
static int16_t g_output_a[TEST_FRAMES * TEST_CHANNELS];
static int16_t g_output_b[TEST_FRAMES * TEST_CHANNELS];
static int16_t g_overlap[TEST_FRAMES * TEST_CHANNELS];
static uint32_t test_prng(uint32_t *state)
{
    uint32_t value = *state;

    value ^= value << 13;
    value ^= value >> 17;
    value ^= value << 5;
    *state = value;
    return value;
}

static void fill_stereo(uint32_t seed, int mono)
{
    size_t frame;

    for (frame = 0; frame < TEST_FRAMES; ++frame) {
        int16_t left = (int16_t)((int32_t)(test_prng(&seed) >> 16) - 32768);
        int16_t right = mono ? left :
            (int16_t)((int32_t)(test_prng(&seed) >> 16) - 32768);

        g_input[frame * 2] = (int16_t)(left / 2);
        g_input[frame * 2 + 1] = (int16_t)(right / 2);
    }
}

static void fill_sine(float frequency_hz, int anti_phase)
{
    const double phase_step = 6.28318530717958647693 *
        (double)frequency_hz / (double)SPA_STEREO_UPMIX_SAMPLE_RATE;
    size_t frame;

    for (frame = 0; frame < TEST_FRAMES; ++frame) {
        int16_t sample = (int16_t)lrint(32700.0 *
            sin(phase_step * (double)frame));

        g_input[frame * 2] = sample;
        g_input[frame * 2 + 1] = anti_phase ? (int16_t)-sample : sample;
    }
}

static uint64_t channel_energy(
    const int16_t *pcm6, unsigned channel, size_t first_frame)
{
    uint64_t energy = 0;
    size_t frame;

    for (frame = first_frame; frame < TEST_FRAMES; ++frame) {
        int64_t sample = pcm6[frame * TEST_CHANNELS + channel];

        energy += (uint64_t)(sample * sample);
    }
    return energy;
}

static void assert_cabin_buses_bounded(
    const int16_t *pcm6, size_t frames)
{
    const double limit = 32275.01;
    const float *matrix = spa_stereo_upmix_input_matrix();
    size_t frame;

    for (frame = 0; frame < frames; ++frame) {
        const int16_t *sample = pcm6 + frame * TEST_CHANNELS;
        unsigned bus, ch;
        for (ch = 0; ch < 6; ++ch)
            assert(fabs((double)sample[ch]) <= limit);
        for (bus = 0; bus < 8; ++bus) {
            double value = 0.0;
            for (ch = 0; ch < 6; ++ch) value += matrix[ch * 8 + bus] * (double)sample[ch];
            assert(fabs(value) <= limit);
        }
    }
}

static void make_scene_config(struct spa_stereo_upmix_config *config, int lfe)
{
    spa_stereo_upmix_default_config(config);
    config->backend = SPA_STEREO_UPMIX_SCENE;
    spa_stereo_upmix_config_set_lfe(config, lfe);
}

static void process_blocks(struct spa_stereo_upmix *state,
                           const int16_t *input, int16_t *output)
{
    size_t frame = 0;

    while (frame < TEST_FRAMES) {
        size_t count = TEST_FRAMES - frame;

        if (count > SPA_STEREO_UPMIX_MAX_FRAMES)
            count = SPA_STEREO_UPMIX_MAX_FRAMES;
        assert(spa_stereo_upmix_process_s16(
                   state, input + frame * 2, count,
                   output + frame * TEST_CHANNELS, count) ==
               SPA_STEREO_UPMIX_OK);
        frame += count;
    }
}

static void test_default_validation_and_fail_closed(void)
{
    static struct spa_stereo_upmix state;
    static struct spa_stereo_upmix before;
    struct spa_stereo_upmix_config config;
    int16_t input[2] = { 123, -456 };
    int16_t output[12];
    int16_t untouched[12];

    spa_stereo_upmix_default_config(&config);
    assert(config.sample_rate_hz == SPA_STEREO_UPMIX_SAMPLE_RATE);
    assert(config.front_gain_q15 == SPA_STEREO_UPMIX_FRONT_Q15_DEFAULT);
    assert(config.lfe_gain_q15 == SPA_STEREO_UPMIX_LFE_Q15_DEFAULT);
    assert(config.lfe_enabled == 0);
    assert(config.backend == SPA_STEREO_UPMIX_OFF);
    assert(config.scene_mask_blob == NULL);
    assert(config.scene_mask_provider == NULL);
    assert(config.scene.n_fft == SCENE_NFFT && config.scene.hop == SCENE_HOP);
    assert(spa_stereo_upmix_backend_supported(SPA_STEREO_UPMIX_OFF));
    assert(spa_stereo_upmix_backend_supported(SPA_STEREO_UPMIX_SCENE));
    assert(!spa_stereo_upmix_backend_supported(
               (enum spa_stereo_upmix_backend)2));

    memset(&state, 0, sizeof(state));
    memset(output, 0x5a, sizeof(output));
    memcpy(untouched, output, sizeof(output));
    assert(spa_stereo_upmix_process_s16(&state, input, 1, output, 1) ==
           SPA_STEREO_UPMIX_ERROR_NOT_INITIALIZED);
    assert(memcmp(output, untouched, sizeof(output)) == 0);

    /* an out-of-range scene knob is a config error, not a clamp */
    config.backend = SPA_STEREO_UPMIX_SCENE;
    config.scene.alpha = 2.0f;
    assert(spa_stereo_upmix_init(&state, &config) ==
           SPA_STEREO_UPMIX_ERROR_CONFIG);
    make_scene_config(&config, 1);
    config.scene_lookahead = SPA_SCENE_LOOKAHEAD_MAX + 1u;
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_ERROR_CONFIG);
    config.backend = (enum spa_stereo_upmix_backend)2;
    assert(spa_stereo_upmix_init(&state, &config) ==
           SPA_STEREO_UPMIX_ERROR_UNSUPPORTED);
    make_scene_config(&config, 1);
    config.sample_rate_hz = 44100;
    assert(spa_stereo_upmix_init(&state, &config) ==
           SPA_STEREO_UPMIX_ERROR_CONFIG);
    /* The static centre-bus worst case is no longer a config error: the
     * per-sample LFE cabin limit is the rail guard (LFE assist +9.5 dB). */
    make_scene_config(&config, 1);
    config.front_gain_q15 = SPA_STEREO_UPMIX_FRONT_Q15_DEFAULT;
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
    make_scene_config(&config, 1);
    config.lfe_gain_q15 = SPA_STEREO_UPMIX_LFE_Q15_MAX + 1u;
    assert(spa_stereo_upmix_init(&state, &config) ==
           SPA_STEREO_UPMIX_ERROR_CONFIG);

    make_scene_config(&config, 1);
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
    before = state;
    memset(output, 0x5a, sizeof(output));
    memcpy(untouched, output, sizeof(output));
    assert(spa_stereo_upmix_process_s16(
               &state, input, SPA_STEREO_UPMIX_MAX_FRAMES + 1u,
               output, SPA_STEREO_UPMIX_MAX_FRAMES + 1u) ==
           SPA_STEREO_UPMIX_ERROR_BLOCK_TOO_LARGE);
    assert(memcmp(&state, &before, sizeof(state)) == 0);
    assert(memcmp(output, untouched, sizeof(output)) == 0);
    assert(spa_stereo_upmix_process_s16(&state, input, 1, output, 0) ==
           SPA_STEREO_UPMIX_ERROR_OUTPUT_TOO_SMALL);
    assert(spa_stereo_upmix_process_s16(&state, NULL, 1, output, 1) ==
           SPA_STEREO_UPMIX_ERROR_ARGUMENT);
    assert(spa_stereo_upmix_process_s16(&state, input, 1, NULL, 1) ==
           SPA_STEREO_UPMIX_ERROR_ARGUMENT);
    assert(spa_stereo_upmix_process_s16(&state, NULL, 0, NULL, 0) ==
           SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_process_s16(
               &state, input, 1, (int16_t *)(void *)&state, 1) ==
           SPA_STEREO_UPMIX_ERROR_STATE_OVERLAP);
    assert(memcmp(&state, &before, sizeof(state)) == 0);
}

static void test_off_is_exact_and_overlap_safe(void)
{
    static struct spa_stereo_upmix state;
    struct spa_stereo_upmix_config config;
    size_t frame;

    fill_stereo(UINT32_C(0x4f464621), 0);
    spa_stereo_upmix_default_config(&config);
    config.front_gain_q15 = 1;
    config.lfe_enabled = 1;
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
    process_blocks(&state, g_input, g_output_a);
    for (frame = 0; frame < TEST_FRAMES; ++frame) {
        const int16_t *out = g_output_a + frame * TEST_CHANNELS;

        assert(out[0] == g_input[frame * 2]);
        assert(out[1] == g_input[frame * 2 + 1]);
        assert(out[2] == 0 && out[3] == 0 && out[4] == 0 && out[5] == 0);
    }

    memcpy(g_overlap, g_input,
           SPA_STEREO_UPMIX_MAX_FRAMES * 2 * sizeof(g_input[0]));
    assert(spa_stereo_upmix_reset(&state) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_process_s16(
               &state, g_overlap, SPA_STEREO_UPMIX_MAX_FRAMES,
               g_overlap, SPA_STEREO_UPMIX_MAX_FRAMES) ==
           SPA_STEREO_UPMIX_OK);
    assert(memcmp(g_overlap, g_output_a,
                  SPA_STEREO_UPMIX_MAX_FRAMES * TEST_CHANNELS *
                      sizeof(g_output_a[0])) == 0);
}

static void test_lfe_v2_phase_frequency_and_cabin_bounds(void)
{
    static struct spa_stereo_upmix state;
    struct spa_stereo_upmix_config config;
    uint64_t low_energy;
    uint64_t anti_energy;
    uint64_t crossover_energy;
    uint64_t high_energy;
    int32_t low_peak = 0;
    size_t frame;

    make_scene_config(&config, 1);

    fill_sine(40.0f, 0);
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
    process_blocks(&state, g_input, g_output_a);
    low_energy = channel_energy(
        g_output_a, SPA_STEREO_UPMIX_CHANNEL_LFE, 4096);
    for (frame = 4096; frame < TEST_FRAMES; ++frame) {
        int32_t sample = g_output_a[frame * TEST_CHANNELS +
                                    SPA_STEREO_UPMIX_CHANNEL_LFE];

        if (sample < 0) sample = -sample;
        if (sample > low_peak) low_peak = sample;
    }
    assert(low_energy > UINT64_C(10000000000));
    assert(low_peak > 2750);
    assert_cabin_buses_bounded(g_output_a, TEST_FRAMES);

    fill_sine(40.0f, 1);
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
    process_blocks(&state, g_input, g_output_b);
    anti_energy = channel_energy(
        g_output_b, SPA_STEREO_UPMIX_CHANNEL_LFE, 4096);
    assert(anti_energy > low_energy / 2u);
    assert_cabin_buses_bounded(g_output_b, TEST_FRAMES);

    /* The assist corner is 60 Hz (LR4): 96 Hz sits 1.6 octaves above it,
     * -16 dB by design; the retired 95-Hz punch branch would pass 96 Hz. */
    fill_sine(96.0f, 0);
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
    process_blocks(&state, g_input, g_output_b);
    crossover_energy = channel_energy(
        g_output_b, SPA_STEREO_UPMIX_CHANNEL_LFE, 4096);
    assert(crossover_energy * 20u < low_energy);
    assert_cabin_buses_bounded(g_output_b, TEST_FRAMES);

    fill_sine(500.0f, 0);
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
    process_blocks(&state, g_input, g_output_b);
    high_energy = channel_energy(
        g_output_b, SPA_STEREO_UPMIX_CHANNEL_LFE, 4096);
    assert(high_energy * 1000u < low_energy);
    assert_cabin_buses_bounded(g_output_b, TEST_FRAMES);
}

/* The door relief is a 42-66 Hz band-pass (round 3): at 50 Hz it must take a
 * real cut out of front L/R (-2.4 dB, the sub plays what leaves), while above
 * 80 Hz - where nothing but the door woofers would carry it - it must stay
 * under 1.2 dB.  A wide 72 Hz band here left 80-160 Hz played by nobody. */
static void test_door_relief_band(void)
{
    static struct spa_stereo_upmix state;
    struct spa_stereo_upmix_config config;
    uint64_t lfe_energy;
    size_t frame;

    make_scene_config(&config, 1);
    for (int probe = 0; probe < 3; ++probe) {
        const float frequency = probe == 0 ? 50.0f : probe == 1 ? 100.0f : 160.0f;
        uint64_t in_energy = 0, out_energy;
        double ratio;

        fill_sine(frequency, 0);
        assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
        process_blocks(&state, g_input, g_output_a);
        for (frame = 4096; frame < TEST_FRAMES; ++frame)
            in_energy += (uint64_t)(int64_t)g_input[frame * 2] *
                         g_input[frame * 2];
        out_energy = channel_energy(
            g_output_a, SPA_STEREO_UPMIX_CHANNEL_L, 4096);
        ratio = (double)out_energy / (double)(in_energy + 1u);
        if (probe == 0) assert(ratio > 0.45 && ratio < 0.78);
        else if (probe == 1) assert(ratio > 0.80 && ratio < 1.10);
        else assert(ratio > 0.84 && ratio < 1.12);
        assert_cabin_buses_bounded(g_output_a, TEST_FRAMES);
    }

    /* What the relief removes, the sub must still carry: the assist stays
     * alive at 50 Hz (its 65 Hz LR4 corner) while the relief is deepest. */
    fill_sine(50.0f, 0);
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
    process_blocks(&state, g_input, g_output_a);
    lfe_energy = channel_energy(
        g_output_a, SPA_STEREO_UPMIX_CHANNEL_LFE, 4096);
    assert(lfe_energy > UINT64_C(1000000000));
    assert_cabin_buses_bounded(g_output_a, TEST_FRAMES);
}

static void test_corrected_guard_extremes(void)
{
    uint32_t seed = 721u;
    unsigned n, ch;
    int16_t sample[6], before[6];
    /* The J525 post-C4B4F/C4ED3 speaker-circuit matrix. */
    const float *m = spa_stereo_upmix_input_matrix();
    assert(fabsf(m[0] - .8360f) < 1e-7f);           /* L -> cfg00/01 */
    assert(fabsf(m[2] - .4040f) < 1e-7f);           /* L -> cfg10 */
    assert(fabsf(m[3] - .000011220f) < 1e-7f);       /* broadband L decoupled (-99 dB floor) */
    assert(fabsf(m[2 * 8 + 2] - .7180f) < 1e-7f);   /* C -> cfg10 */
    assert(fabsf(m[3 * 8 + 3] - 1.0000f) < 1e-7f);  /* MOST LFE channel rail */
    assert(fabsf(m[4 * 8 + 4] - 1.3390f) < 1e-7f);  /* Ls -> cfg08 (+4 dB C4B4F / 0.81) */
    assert(fabsf(m[4 * 8 + 6] - 1.2680f) < 1e-7f);  /* Ls -> cfg07 (-6 dB C4B4F / 0.95) */
    for (n = 0; n < 30000; ++n) {
        for (ch = 0; ch < 6; ++ch) {
            seed = seed * 1664525u + 1013904223u;
            before[ch] = sample[ch] = (int16_t)(seed >> 16);
        }
        if (n % 3 == 0) sample[3] = before[3] = 0;
        spa_stereo_upmix_test_guard_s16(sample, n % 2);
        assert_cabin_buses_bounded(sample, 1);
        if (before[3] == 0) assert(sample[3] == 0);
        assert((int32_t)sample[3] * before[3] >= 0);
        assert(abs((int)sample[3]) <= abs((int)before[3]));
    }
}

/* The guard is a limiter, not a clipper: a loud hard-left tone makes the rear
 * rows overflow a bus on every cycle.  With the reduction held between frames
 * the output is still a sine; recomputing the gain from each frame's own peak
 * (the code until 2026-11-11) gave 30 % THD+N on this rear channel.  The bus bound must hold
 * through the attack as well, and a reset must drop the held reduction. */
static void test_guard_limits_without_clipping(void)
{
    enum { N = 288000, BLOCK = 768, TAIL = 48000 };   /* 6 s: the scene has settled */
    static struct spa_stereo_upmix state;
    static int16_t in[N * 2], out[N * TEST_CHANNELS];
    struct spa_stereo_upmix_config config;
    const double w = 2.0 * 3.14159265358979323846 * 1000.0 / 48000.0;
    double ss = 0, cc = 0, sc = 0, xs = 0, xc = 0, fit = 0, residual = 0, a, b, det;
    size_t i, f;

    for (i = 0; i < N; ++i) {
        in[2 * i] = (int16_t)lrint(32767.0 * sin(w * (double)i));
        in[2 * i + 1] = 0;
    }
    make_scene_config(&config, 1);
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
    for (f = 0; f < N; f += BLOCK)
        assert(spa_stereo_upmix_process_s16(&state, in + f * 2, BLOCK,
                                            out + f * TEST_CHANNELS, BLOCK) == SPA_STEREO_UPMIX_OK);
    assert_cabin_buses_bounded(out, N);
    assert(state._runtime._guard_reduction[1] > 0.0f);       /* it really was limiting: the rears, */
    assert(state._runtime._guard_reduction[0] == 0.0f);      /* and the front is not turned down for them */
    assert(state._runtime._tx_trim > 0.0f);                  /* the scene came down instead */
    for (i = N - TAIL; i < N; ++i) {
        const double s = sin(w * (double)i), c = cos(w * (double)i);
        const double x = out[i * TEST_CHANNELS + SPA_STEREO_UPMIX_CHANNEL_LS];
        ss += s * s; cc += c * c; sc += s * c; xs += x * s; xc += x * c;
    }
    det = ss * cc - sc * sc;
    a = (xs * cc - xc * sc) / det;
    b = (xc * ss - xs * sc) / det;
    for (i = N - TAIL; i < N; ++i) {
        const double model = a * sin(w * (double)i) + b * cos(w * (double)i);
        const double x = out[i * TEST_CHANNELS + SPA_STEREO_UPMIX_CHANNEL_LS];
        fit += model * model;
        residual += (x - model) * (x - model);
    }
    assert(fit > 0.0 && sqrt(residual / fit) < 0.03);        /* was 0.30, now ~0.005 */
    assert(spa_stereo_upmix_reset(&state) == SPA_STEREO_UPMIX_OK);
    assert(state._runtime._guard_reduction[0] == 0.0f &&
           state._runtime._guard_reduction[1] == 0.0f &&
           state._runtime._guard_reduction[2] == 0.0f);
}

static uint32_t g_scene_boundaries, g_scene_rows;
static uint64_t g_scene_last_pushed;

static void scene_observer(uint64_t pushed, const float *elig, const float *prot)
{
    assert(pushed % 512u == 256u);
    assert(g_scene_boundaries == 0 || pushed == g_scene_last_pushed + 512u);
    assert((elig == NULL) == (prot == NULL));
    g_scene_last_pushed = pushed;
    g_scene_boundaries++;
    if (elig) {
        g_scene_rows++;
        assert(elig[0] == 0.0f && prot[0] == 1.0f && elig[SMASK_BINS - 1] == 0.0f);
    }
}

static void test_scene_backend_smoke(void)
{
    static struct spa_stereo_upmix state;
    static struct scene_mask_weights blob;
    struct spa_stereo_upmix_config config;
    size_t frame, count;
    unsigned i;
    int nonzero = 0;

    fill_stereo(UINT32_C(0x5343454e), 0);
    spa_stereo_upmix_default_config(&config);
    config.backend = SPA_STEREO_UPMIX_SCENE;
    assert(config.scene_mask_blob == NULL);
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
    assert(state.config.front_gain_q15 == 32768u);
    assert(!state._runtime._scene_mask_on);
    process_blocks(&state, g_input, g_output_a);
    for (frame = 0; frame < TEST_FRAMES; ++frame) {
        const int16_t *out = g_output_a + frame * TEST_CHANNELS;

        assert(out[SPA_STEREO_UPMIX_CHANNEL_C] == 0);
        assert(out[SPA_STEREO_UPMIX_CHANNEL_LFE] == 0);
        if (frame < SPA_SCENE_LATENCY_FRAMES)
            assert(!out[0] && !out[1] && !out[4] && !out[5]);
        else if (out[0] || out[1] || out[4] || out[5])
            nonzero = 1;
    }
    assert(nonzero);
    assert(spa_stereo_upmix_scene_track_change(&state) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_reset(&state) == SPA_STEREO_UPMIX_OK);
    process_blocks(&state, g_input, g_output_b);
    assert(memcmp(g_output_a, g_output_b, sizeof(g_output_a)) == 0);
    assert(spa_stereo_upmix_reset(&state) == SPA_STEREO_UPMIX_OK);
    for (frame = 0; frame < TEST_FRAMES; frame += count) {
        count = TEST_FRAMES - frame < 100 ? TEST_FRAMES - frame : 100;
        assert(spa_stereo_upmix_process_s16(&state, g_input + frame * 2, count,
                                            g_output_b + frame * TEST_CHANNELS, count) ==
               SPA_STEREO_UPMIX_OK);
    }
    assert(memcmp(g_output_a, g_output_b, sizeof(g_output_a)) == 0);

    /* the setter: the exact size, magic and dimensions or nothing */
    memset(&blob, 0, sizeof(blob));
    spa_stereo_upmix_config_set_scene_mask_blob(&config, &blob, sizeof(blob));
    assert(config.scene_mask_blob == NULL);
    memcpy(blob.magic, SMASK_MAGIC, sizeof(blob.magic));
    blob.ch = SMASK_CH;
    blob.hidden = SMASK_HID;
    blob.n_out = SMASK_OUT;
    for (i = 0; i < SMASK_FEAT; ++i) blob.feat_std[i] = 1.0f;
    spa_stereo_upmix_config_set_scene_mask_blob(&config, &blob, sizeof(blob) - 1u);
    assert(config.scene_mask_blob == NULL);
    spa_stereo_upmix_config_set_scene_mask_blob(&config, &blob, sizeof(blob));
    assert(config.scene_mask_blob == &blob);
    blob.ch = SMASK_CH + 1u;
    spa_stereo_upmix_config_set_scene_mask_blob(&config, &blob, sizeof(blob));
    assert(config.scene_mask_blob == NULL);
    blob.ch = SMASK_CH;
    spa_stereo_upmix_config_set_scene_mask_blob(&config, &blob, sizeof(blob));
    assert(config.scene_mask_blob == &blob);

    /* zero weights: every posterior sigmoid(0) = 0.5, no eligible output ->
     * elig 0 / prot 1, so the duck engages and the LFE steering sees 0.5 */
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
    assert(state._runtime._scene_mask_on);
    spa_stereo_upmix_test_scene_mask_observer = scene_observer;
    process_blocks(&state, g_input, g_output_b);
    assert(g_scene_boundaries == (TEST_FRAMES - 256u) / 512u + 1u);
    assert(g_scene_rows == g_scene_boundaries - 2u);
    assert(memcmp(g_output_a, g_output_b, sizeof(g_output_a)) != 0);
    assert(state._runtime._scene_lfe_bass > 0.4f && state._runtime._scene_lfe_bass <= 0.5f);
    assert(state._runtime._scene_lfe_drum > 0.4f && state._runtime._scene_lfe_drum <= 0.5f);
    for (frame = 0; frame < TEST_FRAMES; ++frame) {
        const int16_t *out = g_output_b + frame * TEST_CHANNELS;

        /* the centre (default 1) follows the net's vocal row (0.5 here): silent before the latency */
        assert(out[SPA_STEREO_UPMIX_CHANNEL_LFE] == 0);
        if (frame < SPA_SCENE_LATENCY_FRAMES)
            assert(!out[0] && !out[1] && !out[2] && !out[4] && !out[5]);
    }
    /* reset with the net: the same cadence and the same render again */
    g_scene_boundaries = g_scene_rows = 0;
    assert(spa_stereo_upmix_reset(&state) == SPA_STEREO_UPMIX_OK);
    process_blocks(&state, g_input, g_overlap);
    spa_stereo_upmix_test_scene_mask_observer = NULL;
    assert(g_scene_rows == g_scene_boundaries - 2u);
    assert(memcmp(g_overlap, g_output_b, sizeof(g_output_b)) == 0);

    config.backend = SPA_STEREO_UPMIX_OFF;
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_scene_track_change(&state) == SPA_STEREO_UPMIX_ERROR_UNSUPPORTED);
    assert(spa_stereo_upmix_scene_track_change(NULL) == SPA_STEREO_UPMIX_ERROR_ARGUMENT);
}

/* SCENE with the mask net on the worker (scene_mask_worker.h), the same
 * zero-weight blob (rows elig 0 / prot 1).  Three runs:
 *  1. driven by hand (no thread, every job stepped after each block): every
 *     row is applied at the boundary after its own, never earlier, from the
 *     fourth boundary on (the audio-thread net: the third), no job refused,
 *     and the two renders agree until the first row lands;
 *  2. a thread whose net sleeps 1 ms, a driver paced at half realtime: no job
 *     is lost (busy 0, every job completed), rows one or two boundaries late
 *     (two when a 768-frame block holds two boundaries), in order, each once;
 *     reset() re-primes the net under a new generation;
 *  3. a net slower than the driver (5 ms per control, the driver unpaced):
 *     jobs are refused instead of waited for (busy > 0), the rows that come
 *     are still in order and late, nothing is lost from the accounting. */
static struct spa_stereo_upmix g_worker_state;    /* the observer reads its sequence numbers */
static struct spa_stereo_upmix g_sync_state;
static struct spa_scene_mask_worker g_worker;
static uint32_t g_worker_rows, g_worker_boundaries, g_worker_last_sequence;
static uint32_t g_worker_first_row_boundary, g_worker_max_lateness;
static unsigned g_worker_sleep_ms;

static void worker_observer(uint64_t pushed, const float *elig, const float *prot)
{
    const struct spa_stereo_upmix_runtime *rt = &g_worker_state._runtime;
    uint32_t lateness;

    assert(pushed % 512u == 256u);
    assert((elig == NULL) == (prot == NULL));
    g_worker_boundaries++;
    if (!elig) return;
    /* the row of job s is applied at a boundary strictly after the one that submitted s */
    assert(rt->_scene_mask_row.sequence < rt->_scene_mask_sequence);
    assert(rt->_scene_mask_row.sequence > g_worker_last_sequence);   /* in order, each once */
    lateness = rt->_scene_mask_sequence - rt->_scene_mask_row.sequence;
    if (lateness > g_worker_max_lateness) g_worker_max_lateness = lateness;
    g_worker_last_sequence = rt->_scene_mask_row.sequence;
    if (!g_worker_rows) g_worker_first_row_boundary = g_worker_boundaries;
    g_worker_rows++;
    assert(elig[0] == 0.0f && prot[0] == 1.0f && elig[SMASK_BINS - 1] == 0.0f);
}

/* One shared FFT/trunk; the late vocal row and every rear/LFE row share a
 * timestamp. Bad blobs leave the instance untouched; reset must replay. */
static void test_vocal_net_runtime_and_worker_row(void)
{
    extern float spa_scene_voc_test_tanh(float x);
    static unsigned char blob[SVOC_BLOB_BYTES] SMASK_ALIGN16, bad[SVOC_BLOB_BYTES] SMASK_ALIGN16;
    static struct scene_voc voc, twin;
    static struct scene_mask ref;
    static struct spa_scene_mask_worker worker;
    static struct spa_scene_mask_row row;
    static float input[40][SMASK_HOP*2], rows[40][SMASK_BINS];
    static float posts[40][SMASK_OUT][SMASK_BINS], elig[40][SMASK_BINS], lf[40][2];
    const uint32_t hdr[7]={SS_UCH,SS_UH,SS_FH,SS_GH,SS_VH,1,0};
    const size_t skip=36+20,nfloat=(SVOC_BLOB_BYTES-skip)/4;
    struct scene_mask_weights *bw=(struct scene_mask_weights *)(void *)(blob+36);
    const struct spa_scene_mask_provider *prov;
    uint32_t seed=UINT32_C(0x564f4331);
    size_t i; int c,k,K;
    for (k = -120000; k <= 120000; k++) {
        const float x = (float)k / 10000.0f, y = spa_scene_voc_test_tanh(x);
        assert(fabsf(y) <= 1.0f && fabsf(y - tanhf(x)) < 1.0e-6f);
    }
    memcpy(blob,SVOC_MAGIC,8); memcpy(blob+8,hdr,sizeof hdr);
    for(i=0;i<nfloat;i++) {
        float f;
        seed=seed*UINT32_C(1664525)+UINT32_C(1013904223);
        f=((float)(seed>>8)/8388608.0f-1)*.15f; memcpy(blob+skip+4*i,&f,4);
    }
    memcpy(bw->magic,SMASK_MAGIC,8);bw->ch=24;bw->hidden=12;bw->n_out=4;
    for(k=0;k<4;k++){bw->feat_mean[k]=k<2?-6.0f:0.0f;bw->feat_std[k]=3.0f;bw->elig_w[k]=k==3?1.0f:0.0f;}
    bw->has_calib=0;
    for(c=0;c<40;c++) for(i=0;i<SMASK_HOP*2;i++) {
        seed=seed*UINT32_C(1664525)+UINT32_C(1013904223);
        input[c][i]=((float)(seed>>8)/8388608.0f-1)*.4f;
    }
    assert(scene_mask_init(&ref,bw)==0);
    for(c=0;c<40;c++) if(scene_mask_control(&ref,input[c],elig[c],NULL)) {
        for(k=0;k<4;k++) memcpy(posts[c][k],ref.post[k],sizeof posts[c][k]);
        spa_scene_mask_lfe_posteriors(&ref,&lf[c][0],&lf[c][1]);
    }
    for(K=0;K<=8;K++) {
        uint32_t late=(uint32_t)K;
        memcpy(blob+32,&late,4);
        assert(scene_voc_init(&voc,blob,sizeof blob)==0);
        assert(voc.late==K && voc.stride==1);
        for(c=0;c<40;c++) {
            int have=scene_voc_control(&voc,input[c],rows[c]);
            assert(have==(c>=2+K));
            if(!have)continue;
            assert(!memcmp(voc.elig,elig[c-K],sizeof voc.elig));
            for(k=1;k<4;k++) assert(!memcmp(voc.post[k],posts[c-K][k],sizeof voc.post[k]));
            assert(voc.lfe_bass==lf[c-K][0] && voc.lfe_drum==lf[c-K][1]);
            for(k=0;k<SMASK_BINS;k++) assert(isfinite(rows[c][k]) && rows[c][k]>=0 && rows[c][k]<=1);
        }
        scene_voc_reset(&voc);
        for(c=0;c<40;c++) {
            float again[SMASK_BINS];
            if(scene_voc_control(&voc,input[c],again)) assert(!memcmp(again,rows[c],sizeof again));
        }
        assert(scene_voc_init(&twin,blob,sizeof blob)==0);
        assert(spa_scene_mask_worker_start_voc(&worker,NULL,&twin,1u,SPA_SCENE_MASK_WORKER_NO_THREAD)==0);
        prov=spa_scene_mask_worker_provider(&worker);prov->reset(prov->context,7u);
        for(c=0;c<40;c++) {
            int have;
            assert(prov->submit(prov->context,7u,(uint32_t)c+1,input[c]));
            assert(spa_scene_mask_worker_step(&worker)==1);
            have=prov->receive(prov->context,7u,&row);assert(have==(c>=2+K));
            if(!have)continue;
            assert(!memcmp(row.voc,rows[c],sizeof row.voc));
            assert(!memcmp(row.elig,elig[c-K],sizeof row.elig));
            assert(!memcmp(row.other,posts[c-K][3],sizeof row.other));
            assert(row.lfe_bass==lf[c-K][0] && row.lfe_drum==lf[c-K][1]);
            assert(row.has_trunk_voc==1u);
            assert(!memcmp(row.trunk_voc,posts[c-K][0],sizeof row.trunk_voc));
            for(k=0;k<SMASK_BINS;k++) {
                assert(row.own[k]==row.voc[k]+posts[c-K][1][k]+posts[c-K][2][k]+posts[c-K][3][k]);
                assert(row.trunk_own[k]==posts[c-K][0][k]+posts[c-K][1][k]+posts[c-K][2][k]+posts[c-K][3][k]);
            }
        }
        spa_scene_mask_worker_stop(&worker);
    }
    /* SCNSPLT2 (CroppedSplitNet M16 & M24, K=0): frozen trunk parity, reset determinism, dual-row worker, bad-blob checks */
    {
        const uint32_t fhs[2] = {16u, 24u};
        int fi;
        for (fi = 0; fi < 2; fi++) {
            const uint32_t fh = fhs[fi];
            const size_t sz = SS2_BLOB_BYTES(fh);
            uint32_t h2[7] = {SS_UCH, SS_UH, fh, SS2_GH, SS2_VH, 1u, 0u};
            memcpy(bad, SS2_MAGIC, 8);
            memcpy(bad + 8, h2, sizeof h2);
            memcpy(bad + 36, blob + 36, sz - 36);
            assert(scene_voc_init(&voc, bad, sz) == 0);
            assert(voc.version == 2 && voc.m_fh == (int)fh && voc.late == 0);
            for (c = 0; c < 20; c++) {
                int have = scene_voc_control(&voc, input[c], rows[c]);
                assert(have == (c >= 2));
                if (!have) continue;
                assert(!memcmp(voc.elig, elig[c], sizeof voc.elig));
                assert(!memcmp(voc.trunk_voc, posts[c][0], sizeof voc.trunk_voc));
                for (k = 1; k < 4; k++) assert(!memcmp(voc.post[k], posts[c][k], sizeof voc.post[k]));
                assert(voc.lfe_bass == lf[c][0] && voc.lfe_drum == lf[c][1]);
                for (k = 0; k < SMASK_BINS; k++) assert(isfinite(rows[c][k]) && rows[c][k] >= 0.0f && rows[c][k] <= 1.0f);
                for (k = SS_MB; k < SMASK_BINS; k++) assert(rows[c][k] == posts[c][0][k]);
            }
            scene_voc_reset(&voc);
            for (c = 0; c < 20; c++) {
                float again[SMASK_BINS];
                if (scene_voc_control(&voc, input[c], again)) assert(!memcmp(again, rows[c], sizeof again));
            }
            assert(scene_voc_init(&twin, bad, sz) == 0);
            assert(spa_scene_mask_worker_start_voc(&worker, NULL, &twin, 1u, SPA_SCENE_MASK_WORKER_NO_THREAD) == 0);
            prov = spa_scene_mask_worker_provider(&worker); prov->reset(prov->context, 9u);
            for (c = 0; c < 20; c++) {
                assert(prov->submit(prov->context, 9u, (uint32_t)c + 1u, input[c]));
                assert(spa_scene_mask_worker_step(&worker) == 1);
                if (!prov->receive(prov->context, 9u, &row)) continue;
                assert(row.has_trunk_voc == 1u);
                assert(!memcmp(row.voc, rows[c], sizeof row.voc));
                assert(!memcmp(row.trunk_voc, posts[c][0], sizeof row.trunk_voc));
                assert(!memcmp(row.elig, elig[c], sizeof row.elig));
                for (k = 0; k < SMASK_BINS; k++)
                    assert(row.trunk_own[k] == posts[c][0][k] + posts[c][1][k] + posts[c][2][k] + posts[c][3][k]);
            }
            spa_scene_mask_worker_stop(&worker);
            assert(scene_voc_init(&twin, bad, sz - 4) != 0);
            assert(scene_voc_init(&twin, bad + 1, sz) != 0); /* misaligned blob rejected */
            { float nan_v = NAN; unsigned char saved[4]; memcpy(saved, bad + sz - 4, 4); memcpy(bad + sz - 4, &nan_v, 4); assert(scene_voc_init(&twin, bad, sz) != 0); memcpy(bad + sz - 4, saved, 4); }
            h2[6] = 1u; memcpy(bad + 8, h2, sizeof h2); assert(scene_voc_init(&twin, bad, sz) != 0); /* K>0 rejected on v2 */
            h2[6] = 0u; h2[2] = 20u; memcpy(bad + 8, h2, sizeof h2); assert(scene_voc_init(&twin, bad, sz) != 0);
        }
    }
    /* Dual-row split->plain->split state transitions & strict closed-only 56->57 early-gate dwell */
    {
        static struct scene_state eng;
        struct scene_config ecfg;
        float elig_r[SMASK_BINS], prot_r[SMASK_BINS], zero_r[SMASK_BINS], one_r[SMASK_BINS];
        scene_cpx XL[SCENE_BINS], XR[SCENE_BINS];
        int hop;
        scene_config_defaults(&ecfg);
        assert(scene_engine_init(&eng, &ecfg) == 0);
        eng.centre_clean_matrix = 1;
        eng.early_gate_on = 1;
        for (k = 0; k < SMASK_BINS; k++) { elig_r[k] = 0.0f; prot_r[k] = 1.0f; zero_r[k] = 0.0f; one_r[k] = 1.0f; }
        /* 1. split -> plain -> split must never leave stale split active */
        scene_engine_set_mask(&eng, elig_r, prot_r, SMASK_BINS);
        scene_engine_set_vocal(&eng, zero_r, zero_r, zero_r, SMASK_BINS, 1.0f);
        scene_engine_set_vocal_split(&eng, one_r, SMASK_BINS, 1);
        assert(eng.have_voc_split == 1 && eng.probe_hops_left == 2);
        scene_engine_set_vocal(&eng, zero_r, zero_r, zero_r, SMASK_BINS, 1.0f);
        assert(eng.have_voc_split == 0 && eng.probe_hops_left == 0);
        /* 2. Exact closed-only 56->57 transition: pre-closure dwell must NOT carry across close,
         * and 56 closed hops keep gate closed while 57th closed hop opens via gate_open_fast */
        memset(XL, 0, sizeof XL); memset(XR, 0, sizeof XR);
        XL[20].re = XR[20].re = 1.0f; /* ~937 Hz centred tone in 220..6000 Hz */
        eng.gate_state = 0; eng.gate_g = 0.0f; eng.gate_seeded = 1;
        eng.e_dif = 0.30f; eng.e_sum = 0.80f; eng.gate_cnt = 0; eng.probe_hold = 0;
        for (hop = 0; hop < 57; hop++) {
            if ((hop & 1) == 0) {
                scene_engine_set_vocal(&eng, one_r, zero_r, one_r, SMASK_BINS, 1.0f);
                scene_engine_set_vocal_split(&eng, one_r, SMASK_BINS, 1);
            }
            scene_engine_frame(&eng, XL, XR, hop);
            if (hop < 56) {
                assert(eng.gate_state == 0 && eng.gate_open_fast == 0u && eng.probe_hold == hop + 1);
            } else {
                assert(eng.gate_state == 1 && eng.gate_open_fast == 1u && eng.probe_hold == 0);
            }
        }
        /* Open state must never accumulate probe_hold */
        scene_engine_set_vocal(&eng, one_r, zero_r, one_r, SMASK_BINS, 1.0f);
        scene_engine_set_vocal_split(&eng, one_r, SMASK_BINS, 1);
        scene_engine_frame(&eng, XL, XR, 58);
        assert(eng.gate_state == 1 && eng.probe_hold == 0);
    }
    assert(scene_voc_init(&twin,blob,sizeof blob-4)!=0);
    memcpy(bad,blob,sizeof bad);bad[0]^=1;assert(scene_voc_init(&twin,bad,sizeof bad)!=0);
    memcpy(bad,blob,sizeof bad);{float nan=NAN;memcpy(bad+sizeof bad-4,&nan,4);}assert(scene_voc_init(&twin,bad,sizeof bad)!=0);
}

/* The net's rows must not depend on the programme level (scene_mask.h, the
 * level reference): the same noise 18 dB quieter gives the same eligibility,
 * and with the reference off it does not -- so the weights here do read level. */
static void test_scene_mask_level_invariant(void)
{
    static struct scene_mask_weights blob;
    static struct scene_mask loud, quiet;
    static float a[SMASK_HOP * 2], b[SMASK_HOP * 2], ea[SMASK_BINS], eb[SMASK_BINS];
    float *w = (float *)(void *)((char *)&blob + offsetof(struct scene_mask_weights, c1_w));
    const size_t count = (sizeof(blob) - offsetof(struct scene_mask_weights, c1_w)) / sizeof(float);
    uint32_t seed = UINT32_C(0x4c56454c);
    double on = 0.0, off = 0.0;
    size_t i;
    int pass, control, k;

    memcpy(blob.magic, SMASK_MAGIC, sizeof(blob.magic));
    blob.ch = SMASK_CH; blob.hidden = SMASK_HID; blob.n_out = SMASK_OUT;
    for (i = 0; i < count; ++i) {
        seed = seed * UINT32_C(1664525) + UINT32_C(1013904223);
        w[i] = ((float)(seed >> 8) / 8388608.0f - 1.0f) * 0.2f;
    }
    for (k = 0; k < SMASK_FEAT; ++k) { blob.feat_mean[k] = k < 2 ? -6.0f : 0.0f; blob.feat_std[k] = 3.0f; }
    for (k = 0; k < SMASK_OUT; ++k) blob.elig_w[k] = k ? 0.0f : 1.0f;   /* one output: the sum must not saturate */
    blob.has_calib = 0.0f;
    assert(scene_mask_weights_valid(&blob));
    for (pass = 0; pass < 2; ++pass) {
        double worst = 0.0;

        assert(scene_mask_init(&loud, &blob) == 0 && scene_mask_init(&quiet, &blob) == 0);
        if (pass) { scene_mask_set_level_ref(&loud, 0.0f); scene_mask_set_level_ref(&quiet, 0.0f); }
        for (control = 0; control < 12; ++control) {
            for (i = 0; i < SMASK_HOP * 2; ++i) {
                seed = seed * UINT32_C(1664525) + UINT32_C(1013904223);
                a[i] = ((float)(seed >> 8) / 8388608.0f - 1.0f) * 0.5f;
                b[i] = a[i] * 0.125f;
            }
            if (scene_mask_control(&loud, a, ea, NULL) != scene_mask_control(&quiet, b, eb, NULL)) assert(0);
            if (control < 4) continue;
            for (k = 0; k < SMASK_BINS; ++k)
                if (fabs((double)ea[k] - (double)eb[k]) > worst) worst = fabs((double)ea[k] - (double)eb[k]);
        }
        if (pass) off = worst; else on = worst;
    }
    assert(on < 1.0e-3);
    assert(off > 20.0 * on && off > 1.0e-2);
}

static int slow_control(struct scene_mask *net, const float *in512, float *elig, float *prot)
{
    struct timespec pause;

    pause.tv_sec = 0;
    pause.tv_nsec = (long)g_worker_sleep_ms * 1000000L;
    if (g_worker_sleep_ms) (void)nanosleep(&pause, NULL);
    return scene_mask_control(net, in512, elig, prot);
}

static void worker_counters_reset(void)
{
    g_worker_rows = g_worker_boundaries = g_worker_last_sequence = 0;
    g_worker_first_row_boundary = g_worker_max_lateness = 0;
}

/* block = 512 (one boundary per block) or 768 (the realtime period, one or
 * two); pace_ms > 0 sleeps between blocks */
static void worker_drive(int16_t *output, size_t block, unsigned pace_ms, int step_by_hand)
{
    size_t frame, count;

    for (frame = 0; frame < TEST_FRAMES; frame += count) {
        count = TEST_FRAMES - frame < block ? TEST_FRAMES - frame : block;
        assert(spa_stereo_upmix_process_s16(&g_worker_state, g_input + frame * 2, count,
                                            output + frame * TEST_CHANNELS, count) ==
               SPA_STEREO_UPMIX_OK);
        if (step_by_hand)
            while (spa_scene_mask_worker_step(&g_worker)) {}
        if (pace_ms) {
            struct timespec pause;

            pause.tv_sec = 0;
            pause.tv_nsec = (long)pace_ms * 1000000L;
            (void)nanosleep(&pause, NULL);
        }
    }
}

static void worker_wait_completed(struct spa_scene_mask_worker_stats *stats)
{
    unsigned attempt;

    for (attempt = 0; attempt < 2000u; ++attempt) {
        struct timespec pause;

        spa_scene_mask_worker_get_stats(&g_worker, stats);
        if (stats->completed == stats->submitted) return;
        pause.tv_sec = 0;
        pause.tv_nsec = 1000000L;
        (void)nanosleep(&pause, NULL);
    }
}

static void test_scene_mask_worker(void)
{
    static struct scene_mask_weights blob;
    struct spa_stereo_upmix_config config;
    struct spa_scene_mask_worker_stats stats;
    size_t frame, first_diff = TEST_FRAMES;
    int centre_seen = 0;
    unsigned i;

    fill_stereo(UINT32_C(0x574f524b), 0);
    memset(&blob, 0, sizeof(blob));
    memcpy(blob.magic, SMASK_MAGIC, sizeof(blob.magic));
    blob.ch = SMASK_CH;
    blob.hidden = SMASK_HID;
    blob.n_out = SMASK_OUT;
    for (i = 0; i < SMASK_FEAT; ++i) blob.feat_std[i] = 1.0f;
    spa_stereo_upmix_default_config(&config);
    config.backend = SPA_STEREO_UPMIX_SCENE;
    spa_stereo_upmix_config_set_scene_mask_blob(&config, &blob, sizeof(blob));
    assert(config.scene_mask_blob == &blob);

    /* the audio-thread reference */
    assert(spa_stereo_upmix_init(&g_sync_state, &config) == SPA_STEREO_UPMIX_OK);
    process_blocks(&g_sync_state, g_input, g_output_a);

    /* 1. by hand */
    assert(spa_scene_mask_worker_start(NULL, &blob, 1u, 0) == -1);
    assert(spa_scene_mask_worker_start(&g_worker, &blob, 1u, SPA_SCENE_MASK_WORKER_NO_THREAD) == 0);
    spa_stereo_upmix_config_set_scene_mask_provider(&config, spa_scene_mask_worker_provider(&g_worker));
    assert(config.scene_mask_provider != NULL);
    assert(spa_stereo_upmix_init(&g_worker_state, &config) == SPA_STEREO_UPMIX_OK);
    assert(g_worker_state._runtime._scene_mask_on);
    spa_stereo_upmix_test_scene_mask_observer = worker_observer;
    worker_counters_reset();
    worker_drive(g_output_b, 512, 0, 1);
    spa_scene_mask_worker_get_stats(&g_worker, &stats);
    assert(g_worker_boundaries == (TEST_FRAMES - 256u) / 512u + 1u);
    assert(stats.submitted == g_worker_boundaries && stats.completed == g_worker_boundaries);
    assert(stats.busy == 0 && stats.stale_discarded == 0 && stats.superseded == 0);
    assert(stats.resets == 1);
    assert(g_worker_rows == g_worker_boundaries - 3u);      /* sync: boundaries - 2 */
    assert(g_worker_first_row_boundary == 4u);              /* sync: 3 */
    assert(g_worker_max_lateness == 1u);
    for (frame = 0; frame < TEST_FRAMES; ++frame) {
        const int16_t *a = g_output_a + frame * TEST_CHANNELS;
        const int16_t *b = g_output_b + frame * TEST_CHANNELS;

        assert(b[SPA_STEREO_UPMIX_CHANNEL_LFE] == 0);
        /* the centre needs the worker's vocal row: silent until the first one (boundary 4) lands */
        if (frame < 1792u - SPA_SCENE_LATENCY_FRAMES) assert(b[SPA_STEREO_UPMIX_CHANNEL_C] == 0);
        centre_seen |= b[SPA_STEREO_UPMIX_CHANNEL_C] != 0;
        if (first_diff == TEST_FRAMES && memcmp(a, b, TEST_CHANNELS * sizeof(*a)) != 0)
            first_diff = frame;
    }
    /* the audio-thread row lands at 1280 pushed frames, 1024 of latency later
     * in the output: identical before that, different after (the duck starts
     * one control later on the worker) */
    assert(first_diff >= 1280u - SPA_SCENE_LATENCY_FRAMES && first_diff < TEST_FRAMES);
    assert(centre_seen);
    spa_scene_mask_worker_stop(&g_worker);
    assert(spa_scene_mask_worker_provider(&g_worker) == NULL);

    /* 2. a slow net that keeps up */
    g_worker_sleep_ms = 1;
    spa_scene_mask_worker_test_control = slow_control;
    assert(spa_scene_mask_worker_start(&g_worker, &blob, 1u, 0) == 0);
    assert(spa_stereo_upmix_init(&g_worker_state, &config) == SPA_STEREO_UPMIX_OK);
    worker_counters_reset();
    worker_drive(g_output_b, 768, 8, 0);
    worker_wait_completed(&stats);
    assert(stats.submitted == g_worker_boundaries);
    assert(stats.completed == stats.submitted);             /* no job lost */
    assert(stats.busy == 0 && stats.stale_discarded == 0);
    assert(g_worker_rows >= 1u && g_worker_max_lateness >= 1u && g_worker_max_lateness <= 2u);
    /* every completed row past priming was either installed, superseded by a
     * newer one at the same boundary, or is still in the mailbox (at most two) */
    assert(g_worker_rows + stats.superseded <= stats.completed - 2u);
    assert(g_worker_rows + stats.superseded + 2u >= stats.completed - 2u);
    /* reset(): a new generation, the net re-primes, rows come again */
    assert(spa_stereo_upmix_reset(&g_worker_state) == SPA_STEREO_UPMIX_OK);
    worker_counters_reset();
    worker_drive(g_output_b, 768, 8, 0);
    worker_wait_completed(&stats);
    assert(stats.resets >= 2u);
    assert(stats.busy == 0);
    assert(g_worker_rows >= 1u && g_worker_first_row_boundary >= 4u);
    spa_scene_mask_worker_stop(&g_worker);

    /* 3. slower than the driver: overload breaker trips after 3 misses and stops submitting */
    g_worker_sleep_ms = 5;
    assert(spa_scene_mask_worker_start(&g_worker, &blob, 1u, 0) == 0);
    assert(spa_stereo_upmix_init(&g_worker_state, &config) == SPA_STEREO_UPMIX_OK);
    worker_counters_reset();
    worker_drive(g_output_b, 768, 0, 0);
    spa_scene_mask_worker_stop(&g_worker);                  /* joins: the in-flight job finishes */
    spa_scene_mask_worker_get_stats(&g_worker, &stats);
    assert(stats.busy >= 3u);                               /* refused, never waited for */
    assert(g_worker_state._runtime._scene_mask_overload_trips >= 1u);
    assert(stats.submitted + stats.busy < g_worker_boundaries); /* cooldown actually skipped jobs */
    assert(stats.submitted >= stats.completed && stats.submitted - stats.completed <= 2u);
    spa_scene_mask_worker_test_control = NULL;
    spa_stereo_upmix_test_scene_mask_observer = NULL;
    g_worker_sleep_ms = 0;
}

/* MMI levels: OFF is the bypass, input SPA_SCENE_LATENCY_FRAMES late; to/from OFF
 * crossfades and between levels the tuning glides, both over SPA_UPMIX_LEVEL_FADE_MS;
 * init and reset land on the level. */
static void test_scene_levels(void)
{
    enum { N = 48000, BLOCK = 768 };
    static struct spa_stereo_upmix state;
    static int16_t in[N * 2], out[N * TEST_CHANNELS];
    struct spa_stereo_upmix_config config;
    const size_t fade = (size_t)SPA_UPMIX_LEVEL_FADE_MS * 48u;
    uint32_t seed = UINT32_C(0x4c564c53);
    size_t i, f;
    double rear_early = 0.0, rear_late = 0.0;

    for (i = 0; i < N; ++i) {                     /* quiet noise + a wide offset: guard never binds */
        in[2 * i] = (int16_t)((int32_t)(test_prng(&seed) % 4001u) - 2000);
        in[2 * i + 1] = (int16_t)((int32_t)(test_prng(&seed) % 4001u) - 2000) / 3;
    }
    spa_stereo_upmix_default_config(&config);
    config.backend = SPA_STEREO_UPMIX_SCENE;
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
    spa_stereo_upmix_set_level(&state, 99);                       /* ignored */
    assert(state._level_req == SPA_UPMIX_LEVEL_NORMAL);
    spa_stereo_upmix_set_level(&state, SPA_UPMIX_LEVEL_OFF);
    assert(spa_stereo_upmix_process_s16(&state, in, 1, out, 1) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_reset(&state) == SPA_STEREO_UPMIX_OK);
    assert(state._wet == 0.0f);                                   /* a new stream starts at OFF */
    for (f = 0; f < N; f += BLOCK)
        assert(spa_stereo_upmix_process_s16(&state, in + f * 2, BLOCK < N - f ? BLOCK : N - f,
                                            out + f * TEST_CHANNELS, N) == SPA_STEREO_UPMIX_OK);
    for (f = 0; f < N; ++f) {
        const int16_t *o = out + f * TEST_CHANNELS;
        const int16_t want_l = f < SPA_SCENE_LATENCY_FRAMES ? 0 : in[2 * (f - SPA_SCENE_LATENCY_FRAMES)];
        const int16_t want_r = f < SPA_SCENE_LATENCY_FRAMES ? 0 : in[2 * (f - SPA_SCENE_LATENCY_FRAMES) + 1];
        assert(o[0] == want_l && o[1] == want_r && !o[2] && !o[3] && !o[4] && !o[5]);
    }

    /* OFF -> INTENSE mid-stream: tuning switched, rears fade in, fully wet after the fade */
    spa_stereo_upmix_set_level(&state, SPA_UPMIX_LEVEL_INTENSE);
    for (f = 0; f < N; f += BLOCK)
        assert(spa_stereo_upmix_process_s16(&state, in + f * 2, BLOCK < N - f ? BLOCK : N - f,
                                            out + f * TEST_CHANNELS, N) == SPA_STEREO_UPMIX_OK);
    assert(state._runtime._scene.cfg.alpha == 1.0f && state._runtime._scene.cfg.side_lp_hz == 12000.0f);
    assert(state._wet == 1.0f);
    for (f = 0; f < fade / 4; ++f) rear_early += fabs((double)out[f * TEST_CHANNELS + 4]);
    for (f = fade; f < fade + fade / 4; ++f) rear_late += fabs((double)out[f * TEST_CHANNELS + 4]);
    assert(rear_late > 4.0 * rear_early);                          /* eased in, not stepped */

    /* a state initialised at OFF starts dry, no fade from the scene */
    config.level = SPA_UPMIX_LEVEL_OFF;
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
    assert(state._wet == 0.0f && state._level_applied == SPA_UPMIX_LEVEL_OFF);
    config.level = SPA_UPMIX_LEVEL_COUNT;
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_ERROR_CONFIG);
    config.level = SPA_UPMIX_LEVEL_INTENSE;
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
    assert(state._wet == 1.0f && state._runtime._scene.cfg.alpha == 1.0f);
    config.level = SPA_UPMIX_LEVEL_NORMAL;

    /* NORMAL -> INTENSE glides (one block in: between), then lands on INTENSE */
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
    spa_stereo_upmix_set_level(&state, SPA_UPMIX_LEVEL_INTENSE);
    assert(spa_stereo_upmix_process_s16(&state, in, BLOCK, out, N) == SPA_STEREO_UPMIX_OK);
    assert(state._runtime._scene.cfg.alpha > config.scene.alpha && state._runtime._scene.cfg.alpha < 1.0f);
    assert(state._runtime._scene.cfg.side_lp_hz > 7000.0f && state._runtime._scene.cfg.side_lp_hz < 12000.0f);
    for (f = 0; f < N; f += BLOCK)
        assert(spa_stereo_upmix_process_s16(&state, in + f * 2, BLOCK < N - f ? BLOCK : N - f,
                                            out + f * TEST_CHANNELS, N) == SPA_STEREO_UPMIX_OK);
    assert(state._runtime._scene.cfg.alpha == 1.0f && state._runtime._scene.cfg.side_lp_hz == 12000.0f);

    /* NORMAL restores the configured scene */
    spa_stereo_upmix_set_level(&state, SPA_UPMIX_LEVEL_NORMAL);
    for (f = 0; f < N; f += BLOCK)
        assert(spa_stereo_upmix_process_s16(&state, in + f * 2, BLOCK < N - f ? BLOCK : N - f,
                                            out + f * TEST_CHANNELS, N) == SPA_STEREO_UPMIX_OK);
    assert(state._runtime._scene.cfg.alpha == config.scene.alpha &&
           state._runtime._scene.cfg.side_lp_hz == config.scene.side_lp_hz &&
           state._runtime._scene.cfg.duck_depth == config.scene.duck_depth);
}

static void test_scene_vehicle_refinements(void)
{
    static struct spa_stereo_upmix state_a, state_b;
    struct spa_stereo_upmix_config cfg_a, cfg_b;
    float elig[257], prot[257];
    uint64_t rear_lo_a, rear_lo_b, rear_sub_bleed;
    float normal[SPA_UPMIX_TUNE_SLOTS];
    double bus4_no_bc = 0.0, bus4_bc = 0.0;
    size_t frame;
    int i;

    /* 1. Setter validation and NORMAL <-> INTENSE glide for front_keep_db, wide_pair and the attack hold */
    spa_stereo_upmix_default_config(&cfg_a);
    cfg_a.backend = SPA_STEREO_UPMIX_SCENE;
    spa_stereo_upmix_config_set_vehicle_scene(&cfg_a);       /* what the hook plays */
    assert(spa_stereo_upmix_init(&state_a, &cfg_a) == SPA_STEREO_UPMIX_OK);
    memcpy(normal, state_a._tune, sizeof normal);
    assert(fabsf(state_a._runtime._scene.cfg.front_keep_db - 1.5f) < 1e-6f);
    assert(state_a._runtime._scene.cfg.wide_pair == 1);
    assert(fabsf(state_a._runtime._scene.cfg.wide_pair_alpha - 0.35f) < 1e-6f);
    assert(fabsf(state_a._runtime._scene.cfg.inst_gamma_lo - 1.5f) < 1e-6f);
    assert(fabsf(state_a._runtime._scene.cfg.bleed_cancel - 0.15f) < 1e-6f);

    fill_stereo(UINT32_C(0x56454831), 0);
    spa_stereo_upmix_set_level(&state_a, SPA_UPMIX_LEVEL_INTENSE);
    process_blocks(&state_a, g_input, g_output_a);
    /* 8192 frames (~170 ms) is halfway through the 300 ms glide */
    assert(state_a._runtime._scene.cfg.front_keep_db > 1.5f &&
           state_a._runtime._scene.cfg.front_keep_db < 4.5f);
    assert(state_a._runtime._scene.cfg.wide_pair_alpha > 0.35f &&
           state_a._runtime._scene.cfg.wide_pair_alpha < 0.55f);
    /* every value a level owns: the levels must differ in it for the level to mean anything there,
     * and it glides - a slot left out of the glide steps, one left out of the table never moves */
    for (i = 0; i < SPA_UPMIX_TUNE_SLOTS; ++i) {
        const float lo = fminf(normal[i], state_a._tune_target[i]);
        const float hi = fmaxf(normal[i], state_a._tune_target[i]);

        assert(lo < hi);
        assert(state_a._tune[i] > lo && state_a._tune[i] < hi);
    }
    assert(state_a._tune[8] < normal[8]);         /* the attack hold glides out */
    process_blocks(&state_a, g_input, g_output_a);
    for (i = 0; i < SPA_UPMIX_TUNE_SLOTS; ++i) assert(state_a._tune[i] == state_a._tune_target[i]);
    assert(state_a._tune[8] == 0.0f);             /* INTENSE: the rear keeps its attacks */
    assert(fabsf(state_a._runtime._scene.cfg.front_keep_db - 4.5f) < 1e-5f);
    assert(fabsf(state_a._runtime._scene.cfg.wide_pair_alpha - 0.55f) < 1e-5f);
    /* and back: NORMAL is the same NORMAL, to the bit, whatever was played in between */
    spa_stereo_upmix_set_level(&state_a, SPA_UPMIX_LEVEL_NORMAL);
    process_blocks(&state_a, g_input, g_output_a);
    process_blocks(&state_a, g_input, g_output_a);
    assert(memcmp(normal, state_a._tune, sizeof normal) == 0);

    /* 2. Midband front_anchor: heavy 50 Hz sub-bass must not blind midrange protection */
    for (frame = 0; frame < TEST_FRAMES; ++frame) {
        double sub50 = 14000.0 * sin(6.283185307179586 * 50.0 * (double)frame / 48000.0);
        double mid1k = 4000.0 * sin(6.283185307179586 * 1000.0 * (double)frame / 48000.0);
        g_input[frame * 2]     = (int16_t)lrint(sub50 + mid1k);
        g_input[frame * 2 + 1] = (int16_t)lrint(sub50); /* 1 kHz hard-panned left */
    }
    for (i = 0; i < 257; ++i) { elig[i] = 0.9f; prot[i] = 0.0f; }
    spa_stereo_upmix_default_config(&cfg_a);
    cfg_a.backend = SPA_STEREO_UPMIX_SCENE;
    spa_stereo_upmix_config_set_scene_front_keep_db(&cfg_a, 1.5f);
    assert(spa_stereo_upmix_init(&state_a, &cfg_a) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_scene_set_mask(&state_a, elig, prot, 257) == SPA_STEREO_UPMIX_OK);
    /* 8 blocks (~1.37 s) lets the 0.3 s inst attack + 1.0 s anchor EMA settle
     * now that mid-eligibility bins no longer over-subtract the front early */
    for (i = 0; i < 8; ++i) process_blocks(&state_a, g_input, g_output_a);
    /* The 1 kHz band's anchor must engage (< 0.50) despite the loud 50 Hz sub-bass */
    assert(state_a._runtime._scene.anchor[1] < 0.50f);

    /* 3. inst_gamma_lo < 700 Hz sharpens partial eligibility at 350 Hz */
    fill_sine(350.0f, 0);
    for (i = 0; i < 257; ++i) { elig[i] = 0.45f; prot[i] = 0.0f; }
    spa_stereo_upmix_default_config(&cfg_a);
    cfg_a.backend = SPA_STEREO_UPMIX_SCENE;
    cfg_b = cfg_a;
    spa_stereo_upmix_config_set_scene_inst_gamma_lo(&cfg_b, 1.5f);
    assert(spa_stereo_upmix_init(&state_a, &cfg_a) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_init(&state_b, &cfg_b) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_scene_set_mask(&state_a, elig, prot, 257) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_scene_set_mask(&state_b, elig, prot, 257) == SPA_STEREO_UPMIX_OK);
    process_blocks(&state_a, g_input, g_output_a);
    process_blocks(&state_b, g_input, g_output_b);
    rear_lo_a = channel_energy(g_output_a, SPA_STEREO_UPMIX_CHANNEL_LS, 4096);
    rear_lo_b = channel_energy(g_output_b, SPA_STEREO_UPMIX_CHANNEL_LS, 4096);
    assert(rear_lo_b < (rear_lo_a * 3u) / 4u);

    /* 4. bleed_cancel (0.15) reduces J525 Bus 4 centered 1 kHz bleed without injecting 50 Hz into Ls/Rs */
    fill_sine(1000.0f, 0);
    spa_stereo_upmix_default_config(&cfg_a);
    cfg_a.backend = SPA_STEREO_UPMIX_SCENE;
    cfg_b = cfg_a;
    spa_stereo_upmix_config_set_scene_bleed_cancel(&cfg_b, 0.15f);
    assert(spa_stereo_upmix_init(&state_a, &cfg_a) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_init(&state_b, &cfg_b) == SPA_STEREO_UPMIX_OK);
    process_blocks(&state_a, g_input, g_output_a);
    process_blocks(&state_b, g_input, g_output_b);
    for (frame = 4096; frame < TEST_FRAMES; ++frame) {
        const int16_t *sa = g_output_a + frame * TEST_CHANNELS;
        const int16_t *sb = g_output_b + frame * TEST_CHANNELS;
        double b4a = 0.707945784 * sa[0] + 1.995262315 * sa[4];
        double b4b = 0.707945784 * sb[0] + 1.995262315 * sb[4];
        bus4_no_bc += b4a * b4a;
        bus4_bc += b4b * b4b;
    }
    assert(bus4_bc < bus4_no_bc * 0.45);
    fill_sine(50.0f, 0);
    assert(spa_stereo_upmix_init(&state_b, &cfg_b) == SPA_STEREO_UPMIX_OK);
    process_blocks(&state_b, g_input, g_output_b);
    rear_sub_bleed = channel_energy(g_output_b, SPA_STEREO_UPMIX_CHANNEL_LS, 4096);
    assert(rear_sub_bleed * 100000u < channel_energy(g_output_b, SPA_STEREO_UPMIX_CHANNEL_L, 4096));

    /* 5. Positive SoundCheck gain (+6 dB / 2.0f) applied via spa_stereo_upmix_process_gain_s16
     * runs BEFORE spa_upmix_cabin_guard_s16 and never breaches the J525 cabin buses. */
    {
        float gains[SPA_STEREO_UPMIX_MAX_FRAMES];
        for (frame = 0; frame < SPA_STEREO_UPMIX_MAX_FRAMES; ++frame)
            gains[frame] = 2.0f;
        fill_sine(40.0f, 0);
        make_scene_config(&cfg_a, 1);
        assert(spa_stereo_upmix_init(&state_a, &cfg_a) == SPA_STEREO_UPMIX_OK);
        for (frame = 0; frame < TEST_FRAMES; frame += SPA_STEREO_UPMIX_MAX_FRAMES) {
            assert(spa_stereo_upmix_process_gain_s16(
                       &state_a, g_input + frame * 2,
                       SPA_STEREO_UPMIX_MAX_FRAMES,
                       g_output_a + frame * TEST_CHANNELS,
                       SPA_STEREO_UPMIX_MAX_FRAMES,
                       gains) == SPA_STEREO_UPMIX_OK);
        }
        assert_cabin_buses_bounded(g_output_a, TEST_FRAMES);
        spa_stereo_upmix_set_level(&state_a, SPA_UPMIX_LEVEL_OFF);
        assert(spa_stereo_upmix_reset(&state_a) == SPA_STEREO_UPMIX_OK);
        assert(state_a._level_applied == SPA_UPMIX_LEVEL_OFF);
        assert(state_a._wet == 0.0f);
        for (frame = 0; frame < TEST_FRAMES; frame += SPA_STEREO_UPMIX_MAX_FRAMES) {
            assert(spa_stereo_upmix_process_gain_s16(
                       &state_a, g_input + frame * 2,
                       SPA_STEREO_UPMIX_MAX_FRAMES,
                       g_output_b + frame * TEST_CHANNELS,
                       SPA_STEREO_UPMIX_MAX_FRAMES,
                       gains) == SPA_STEREO_UPMIX_OK);
        }
        assert_cabin_buses_bounded(g_output_b, TEST_FRAMES);
        for (frame = 0; frame < TEST_FRAMES; ++frame) {
            assert(g_output_b[frame * TEST_CHANNELS + SPA_STEREO_UPMIX_CHANNEL_C] == 0);
            assert(g_output_b[frame * TEST_CHANNELS + SPA_STEREO_UPMIX_CHANNEL_LFE] == 0);
            assert(g_output_b[frame * TEST_CHANNELS + SPA_STEREO_UPMIX_CHANNEL_LS] == 0);
            assert(g_output_b[frame * TEST_CHANNELS + SPA_STEREO_UPMIX_CHANNEL_RS] == 0);
        }
    }
}

/* A centred voice near full scale: the power-kept centre is over full scale
 * before the programme gain (SoundCheck).  It has to reach the gain and the
 * guard unclipped: rounding it to S16 first left a flat top at gain * 32767. */
static void test_centre_keeps_headroom_until_the_gain(void)
{
    enum { N = 48000, BLOCK = 768 };
    static struct spa_stereo_upmix state;
    static struct scene_mask_weights blob;
    static int16_t in[N * 2], out[N * TEST_CHANNELS];
    static float half[BLOCK];
    struct spa_stereo_upmix_config config;
    int peak = 0;
    size_t i;

    for (i = 0; i < N; ++i)
        in[2 * i] = in[2 * i + 1] = (int16_t)lrint(30000.0 * sin(2.0 * 3.14159265358979 * 1000.0 * (double)i / 48000.0));
    for (i = 0; i < BLOCK; ++i) half[i] = 0.5f;
    make_scene_config(&config, 0);
    memcpy(blob.magic, SMASK_MAGIC, sizeof(blob.magic));
    blob.ch = SMASK_CH; blob.hidden = SMASK_HID; blob.n_out = SMASK_OUT;
    for (i = 0; i < SMASK_FEAT; ++i) blob.feat_std[i] = 1.0f;
    blob.head_b[0] = 8.0f; /* Strong voice: exercise >0dBFS pre-gain under both centre laws. */
    spa_stereo_upmix_config_set_scene_mask_blob(&config, &blob, sizeof(blob));   /* vocal row approx1 */
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
    for (i = 0; i + BLOCK <= N; i += BLOCK)
        assert(spa_stereo_upmix_process_gain_s16(&state, in + 2 * i, BLOCK, out + i * TEST_CHANNELS,
                                                 BLOCK, half) == SPA_STEREO_UPMIX_OK);
    for (i = N / 2; i + BLOCK <= N; ++i)
        if (abs(out[i * TEST_CHANNELS + SPA_STEREO_UPMIX_CHANNEL_C]) > peak)
            peak = abs(out[i * TEST_CHANNELS + SPA_STEREO_UPMIX_CHANNEL_C]);
    assert(peak > 17500);   /* Strong-vocal endpoint is about21200 aftergain; early S16 clip would stop at16384. */
}

/* Rear dynamics: uncorrelated noise bursts out of silence.  On NORMAL the rear
 * is held back while the onset lasts and is back by the end of the burst; on
 * INTENSE the rear keeps its attack.  The front is never touched, and depth 0
 * is the static scene. */
static void rear_dynamics_burst_ratios(int level, double *head, double *late)
{
    enum { N = 96000, BLOCK = 768, PERIOD = 19200, BURST = 2880 };   /* 60 ms every 400 ms */
    static struct spa_stereo_upmix state;
    static int16_t in[N * 2], on[N * TEST_CHANNELS], off[N * TEST_CHANNELS];
    struct spa_stereo_upmix_config config;
    uint32_t seed = UINT32_C(0x44594e31);
    double head_on = 0, head_off = 0, late_on = 0, late_off = 0;
    size_t i, f, k;

    for (i = 0; i < N; ++i) {
        const int live = i % PERIOD < BURST;
        /* -24 dBFS peaks: the cabin guard never binds, so the front can be compared bit for bit */
        in[2 * i] = live ? (int16_t)(((int32_t)(test_prng(&seed) >> 16) - 32768) / 16) : 0;
        in[2 * i + 1] = live ? (int16_t)(((int32_t)(test_prng(&seed) >> 16) - 32768) / 16) : 0;
    }
    for (k = 0; k < 2; ++k) {
        int16_t *out = k ? off : on;

        make_scene_config(&config, 0);
        spa_stereo_upmix_config_set_scene_dynamics(&config, k ? 0.0f : 1.0f);
        config.level = level;
        assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
        for (f = 0; f < N; f += BLOCK)
            assert(spa_stereo_upmix_process_s16(&state, in + f * 2, BLOCK,
                                                out + f * TEST_CHANNELS, BLOCK) == SPA_STEREO_UPMIX_OK);
    }
    for (i = 0; i < N; ++i)                       /* the front is not this stage's business */
        assert(on[i * TEST_CHANNELS] == off[i * TEST_CHANNELS] &&
               on[i * TEST_CHANNELS + 1] == off[i * TEST_CHANNELS + 1]);
    for (f = 2 * PERIOD; f + PERIOD <= N; f += PERIOD) {             /* settled bursts */
        const size_t onset = f + SPA_SCENE_LATENCY_FRAMES;

        for (i = 0; i < BURST && onset + i < N; ++i) {
            const double a = on[(onset + i) * TEST_CHANNELS + SPA_STEREO_UPMIX_CHANNEL_LS];
            const double b = off[(onset + i) * TEST_CHANNELS + SPA_STEREO_UPMIX_CHANNEL_LS];

            if (i < 480) { head_on += a * a; head_off += b * b; }             /* first 10 ms */
            else if (i >= 2160) { late_on += a * a; late_off += b * b; }      /* 45..60 ms */
        }
    }
    assert(head_off > 0.0 && late_off > 0.0);
    *head = head_on / head_off;
    *late = late_on / late_off;
}

static void test_rear_dynamics_hold_the_attack(void)
{
    double head, late;

    rear_dynamics_burst_ratios(SPA_UPMIX_LEVEL_NORMAL, &head, &late);
    assert(head < 0.80 * late);                   /* held more than 1 dB under where the burst settles */
    assert(late > 0.70 && late < 1.45);           /* and back within 1.6 dB of the static scene */
    rear_dynamics_burst_ratios(SPA_UPMIX_LEVEL_INTENSE, &head, &late);
    assert(head > 0.95 * late);                   /* the attack is the rear's own: not held */
    assert(head < 1.25 * late);                   /* nor pushed: the tail lift lets go inside the look-ahead */
    assert(late > 0.70 && late < 1.60);
}

/* Rear floor: a narrow passage (the same 440 Hz tone in L and R) leaves the
 * INTENSE rear almost empty; with the floor its band is held that many dB
 * under the front bus.  NORMAL has no floor: the same samples with it on or
 * off.  An 80 Hz tone asks for nothing and gets nothing: the rear doors do not play it. */
static double rear_floor_gap_db(int level, float floor_db, double hz, int net, int16_t *out)
{
    enum { N = 96000, BLOCK = 768 };
    static struct spa_stereo_upmix state;
    static struct scene_mask_weights blob;
    static int16_t in[N * 2];
    struct spa_stereo_upmix_config config;
    double front = 0, rear = 0;
    size_t i, f;

    for (i = 0; i < N; ++i)
        in[2 * i] = in[2 * i + 1] = (int16_t)(4000.0 * sin(2.0 * 3.14159265358979 * hz * (double)i / 48000.0));
    make_scene_config(&config, 0);
    /* the floor needs the vocal posterior (no net: no fill, the lead would go behind); a zero net says 0.5 */
    memcpy(blob.magic, SMASK_MAGIC, sizeof(blob.magic));
    blob.ch = SMASK_CH; blob.hidden = SMASK_HID; blob.n_out = SMASK_OUT;
    for (i = 0; i < SMASK_FEAT; ++i) blob.feat_std[i] = 1.0f;
    if (net) spa_stereo_upmix_config_set_scene_mask_blob(&config, &blob, sizeof(blob));
    spa_stereo_upmix_config_set_scene_rear_floor_db(&config, floor_db);
    config.level = level;
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
    for (f = 0; f < N; f += BLOCK)
        assert(spa_stereo_upmix_process_s16(&state, in + f * 2, BLOCK,
                                            out + f * TEST_CHANNELS, BLOCK) == SPA_STEREO_UPMIX_OK);
    for (i = N / 2; i < N; ++i) {                 /* the second second: settled */
        const int16_t *o = out + i * TEST_CHANNELS;

        front += (double)o[SPA_STEREO_UPMIX_CHANNEL_L] * o[SPA_STEREO_UPMIX_CHANNEL_L] +
                 (double)o[SPA_STEREO_UPMIX_CHANNEL_R] * o[SPA_STEREO_UPMIX_CHANNEL_R] +
                 (double)o[SPA_STEREO_UPMIX_CHANNEL_C] * o[SPA_STEREO_UPMIX_CHANNEL_C];
        rear += (double)o[SPA_STEREO_UPMIX_CHANNEL_LS] * o[SPA_STEREO_UPMIX_CHANNEL_LS] +
                (double)o[SPA_STEREO_UPMIX_CHANNEL_RS] * o[SPA_STEREO_UPMIX_CHANNEL_RS];
    }
    assert(front > 0.0);
    return 10.0 * log10(front / (rear + 1.0));
}

static void test_rear_floor_fills_a_narrow_passage(void)
{
    enum { N = 96000 };
    static int16_t a[N * TEST_CHANNELS], b[N * TEST_CHANNELS];
    double gap;

    assert(rear_floor_gap_db(SPA_UPMIX_LEVEL_INTENSE, 0.0f, 440.0, 1, a) > 15.0);   /* the room alone */
    gap = rear_floor_gap_db(SPA_UPMIX_LEVEL_INTENSE, 7.0f, 440.0, 1, a);
    assert(gap > 6.0 && gap < 8.0);
    gap = rear_floor_gap_db(SPA_UPMIX_LEVEL_INTENSE, 10.0f, 440.0, 1, a);
    assert(gap > 9.0 && gap < 11.0);
    (void)rear_floor_gap_db(SPA_UPMIX_LEVEL_NORMAL, 0.0f, 440.0, 1, a);
    (void)rear_floor_gap_db(SPA_UPMIX_LEVEL_NORMAL, 7.0f, 440.0, 1, b);
    assert(memcmp(a, b, sizeof(a)) == 0);
    /* the tone's leakage above 250 Hz is all the floor sees of it: the rear stays 30 dB under */
    gap = rear_floor_gap_db(SPA_UPMIX_LEVEL_INTENSE, 7.0f, 80.0, 1, b);
    assert(gap > 30.0);
    /* no net, no vocal posterior: no fill */
    (void)rear_floor_gap_db(SPA_UPMIX_LEVEL_INTENSE, 0.0f, 440.0, 0, a);
    (void)rear_floor_gap_db(SPA_UPMIX_LEVEL_INTENSE, 7.0f, 440.0, 0, b);
    assert(memcmp(a, b, sizeof(a)) == 0);
}

/* Rear trim: a wide master at full scale asks more of the rear buses than they hold.  The guard's
 * reduction comes back as a smaller scene, so the front keeps what the rear cannot carry; the same
 * material 20 dB lower leaves the trim at exactly zero. */
static double rear_trim_case(int shift, float *trim, float *held_rear)
{
    enum { N = 144000, BLOCK = 768 };
    static struct spa_stereo_upmix state;
    static int16_t in[N * 2], out[N * TEST_CHANNELS];
    struct spa_stereo_upmix_config config;
    uint32_t seed = UINT32_C(0x5452494d);
    double front = 0.0, input = 0.0;
    size_t i, f;

    for (i = 0; i < N * 2; ++i)
        in[i] = (int16_t)(((int32_t)(test_prng(&seed) >> 16) - 32768) >> shift);     /* independent L and R */
    make_scene_config(&config, 0);
    spa_stereo_upmix_config_set_vehicle_scene(&config);
    config.level = SPA_UPMIX_LEVEL_INTENSE;
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
    for (f = 0; f < N; f += BLOCK) {
        size_t chunk = (N - f < BLOCK) ? (N - f) : BLOCK;
        assert(spa_stereo_upmix_process_s16(&state, in + f * 2, chunk, out + f * TEST_CHANNELS, chunk) == SPA_STEREO_UPMIX_OK);
    }
    assert_cabin_buses_bounded(out, N);
    for (i = N * 2 / 3; i < N; ++i) {
        front += (double)out[i * TEST_CHANNELS] * out[i * TEST_CHANNELS] +
                 (double)out[i * TEST_CHANNELS + 1] * out[i * TEST_CHANNELS + 1];
        input += (double)in[2 * i] * in[2 * i] + (double)in[2 * i + 1] * in[2 * i + 1];
    }
    *trim = state._runtime._tx_trim;
    *held_rear = state._runtime._guard_reduction[1];
    return 10.0 * log10(front / input);
}

static void test_rear_trim_keeps_the_front_on_a_loud_master(void)
{
    float trim, held;
    double front = rear_trim_case(4, &trim, &held);   /* -24 dBFS peaks: guard idle */

    assert(trim == 0.0f && held == 0.0f);
    /* With the rear circuits' 1.339x weight, -6 dBFS peaks have headroom and leave
     * tx_scale at 1.00; full-scale (0 dBFS peaks) overflows them and engages rear trim. */
    front = rear_trim_case(1, &trim, &held);
    assert(trim == 0.0f && held < 0.05f);
    front = rear_trim_case(0, &trim, &held);
    printf("rear trim: scene at %.2f, guard on the rear %.2f, front %.1f dB of the input\n", 1.0 - trim, held, front);
    assert(trim > 0.05f && trim < 0.85f);                      /* the scene came down, and settled before its floor */
    assert(held < 0.60f);                                      /* the guard is left with the peaks */
}

static void assert_cabin_buses_bounded_s32(const int32_t *pcm6, size_t frames)
{
    const double limit = 32275.01;
    const float *matrix = spa_stereo_upmix_input_matrix();
    size_t frame;

    for (frame = 0; frame < frames; ++frame) {
        const int32_t *sample = pcm6 + frame * TEST_CHANNELS;
        unsigned bus, ch;
        for (ch = 0; ch < 6; ++ch)
            assert(fabs((double)sample[ch] / 65536.0) <= limit);
        for (bus = 0; bus < 8; ++bus) {
            double value = 0.0;
            for (ch = 0; ch < 6; ++ch)
                value += matrix[ch * 8 + bus] * ((double)sample[ch] / 65536.0);
            assert(fabs(value) <= limit);
        }
    }
}

/* Loud 0 dBFS centred vocal without SoundCheck: power-preserving C reaches
 * ~46340 (+3 dBFS), which previously either clipped C or ducked the entire mix
 * via held[0].  Phantom-centre spillover (held[2]) keeps the vocal centred by
 * symmetrically spilling the excess into L+R while the centre trim (round 9)
 * gives the whole move back: the voice ends phantom, where bus 2 needs
 * nothing, and no whole-mix duck is left standing. */
static void test_centre_spillover_avoids_mix_ducking_and_clipping(void)
{
    enum { N = 96000, BLOCK = 768, TAIL = 24000 };
    static struct spa_stereo_upmix state;
    static struct scene_mask_weights blob;
    static int16_t in[N * 2], out[N * TEST_CHANNELS];
    struct spa_stereo_upmix_config config;
    const double w = 2.0 * 3.14159265358979323846 * 1000.0 / 48000.0;
    float spill_max = 0.0f;
    double fit_l = 0.0;
    unsigned ch;
    size_t i;

    for (i = 0; i < N; ++i)
        in[2 * i] = in[2 * i + 1] = (int16_t)lrint(32767.0 * sin(w * (double)i));

    memset(&blob, 0, sizeof(blob));
    memcpy(blob.magic, SMASK_MAGIC, sizeof(blob.magic));
    blob.ch = SMASK_CH;
    blob.hidden = SMASK_HID;
    blob.n_out = SMASK_OUT;
    for (i = 0; i < SMASK_FEAT; ++i) blob.feat_std[i] = 1.0f;
    blob.head_b[0] = 10.0f;   /* vocal posterior -> ~1.0 so C reaches ~46340 */

    make_scene_config(&config, 1);
    spa_stereo_upmix_config_set_scene_mask_blob(&config, &blob, sizeof(blob));
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);

    for (i = 0; i + BLOCK <= N; i += BLOCK) {
        assert(spa_stereo_upmix_process_s16(&state, in + 2 * i, BLOCK,
                                            out + i * TEST_CHANNELS, BLOCK) == SPA_STEREO_UPMIX_OK);
        if (state._runtime._guard_reduction[2] > spill_max) spill_max = state._runtime._guard_reduction[2];
    }

    assert_cabin_buses_bounded(out, N);
    assert(spill_max > 0.20f);                            /* C spilled smoothly to L+R until the trim took over */
    assert(state._runtime._scene.centre_scale == 1.0f);   /* cap avoids the self-induced trim park */
    assert(state._runtime._guard_reduction[0] < 1.0e-3f); /* no ducking of the mix left (under 0.01 dB, still releasing) */

    for (i = N - TAIL; i < N; ++i) {
        const int16_t *s = out + i * TEST_CHANNELS;
        /* Centered input must spill symmetrically into L and R */
        assert(abs((int)s[0] - (int)s[1]) <= 2);
    }

    for (ch = 0; ch <= SPA_STEREO_UPMIX_CHANNEL_C; ch += 2) {
        double ss = 0, cc = 0, sc = 0, xs = 0, xc = 0, fit = 0, residual = 0, a, b, det;
        for (i = N - TAIL; i < N; ++i) {
            const double sn = sin(w * (double)i), cs = cos(w * (double)i);
            const double x = out[i * TEST_CHANNELS + ch];
            ss += sn * sn; cc += cs * cs; sc += sn * cs; xs += x * sn; xc += x * cs;
        }
        det = ss * cc - sc * sc;
        a = (xs * cc - xc * sc) / det;
        b = (xc * ss - xs * sc) / det;
        for (i = N - TAIL; i < N; ++i) {
            const double model = a * sin(w * (double)i) + b * cos(w * (double)i);
            const double x = out[i * TEST_CHANNELS + ch];
            fit += model * model;
            residual += (x - model) * (x - model);
        }
        /* C is all but empty once the trim has given the move back: what is left of it
         * is judged against the clean tone in L, so a distorted remainder still fails. */
        if (ch == 0) fit_l = fit;
        assert(fit_l > 1e8 && sqrt(residual / fit_l) < 0.03);
    }
}

static void test_s32_preserves_24bit_precision_and_cabin_bounds(void)
{
    enum { N = 12288, BLOCK = 768 };
    static struct spa_stereo_upmix state;
    static float in_quiet_f32[N * 2], out_f32[N * TEST_CHANNELS];
    static int32_t out_s32[N * TEST_CHANNELS];
    static int16_t in_s16[N * 2];
    static float gains[BLOCK];
    struct spa_stereo_upmix_config config;
    const double w = 2.0 * 3.14159265358979323846 * 440.0 / 48000.0;
    int sub_s16_bits = 0;
    size_t i;

    for (i = 0; i < BLOCK; ++i) gains[i] = 0.3548134f;
    /* Quiet -66 dBFS float32 signal with 24-bit detail below S16 LSB */
    for (i = 0; i < N; ++i) {
        in_quiet_f32[2 * i] = (float)(1000000.0 * sin(w * (double)i) / 2147483648.0);
        in_quiet_f32[2 * i + 1] = (float)(800000.0 * cos(w * (double)i) / 2147483648.0);
        in_s16[2 * i] = (int16_t)lrint(32767.0 * sin(w * (double)i));
        in_s16[2 * i + 1] = 0;
    }

    make_scene_config(&config, 1);
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
    for (i = 0; i + BLOCK <= N; i += BLOCK)
        assert(spa_stereo_upmix_process_gain_f32(&state, in_quiet_f32 + 2 * i, BLOCK,
                                                 out_f32 + i * TEST_CHANNELS,
                                                 BLOCK, gains) == SPA_STEREO_UPMIX_OK);
    for (i = 0; i < N * TEST_CHANNELS; ++i)
        out_s32[i] = (int32_t)llround((double)out_f32[i] * 2147483648.0);
    assert_cabin_buses_bounded_s32(out_s32, N);
    for (i = N / 2 * TEST_CHANNELS; i < N * TEST_CHANNELS; ++i)
        if (((uint32_t)out_s32[i] & 0xFF00u) != 0u) sub_s16_bits = 1;
    assert(sub_s16_bits);

    /* Realtime S16 -> S32 bridge path: loud input stays bounded and retains 24-bit DSP LSBs */
    sub_s16_bits = 0;
    assert(spa_stereo_upmix_reset(&state) == SPA_STEREO_UPMIX_OK);
    for (i = 0; i + BLOCK <= N; i += BLOCK)
        assert(spa_stereo_upmix_process_s16_to_s32(&state, in_s16 + 2 * i, BLOCK,
                                                   out_s32 + i * TEST_CHANNELS,
                                                   BLOCK) == SPA_STEREO_UPMIX_OK);
    assert_cabin_buses_bounded_s32(out_s32, N);
    for (i = N / 2 * TEST_CHANNELS; i < N * TEST_CHANNELS; ++i)
        if (((uint32_t)out_s32[i] & 0xFF00u) != 0u) sub_s16_bits = 1;
    assert(sub_s16_bits);

    /* Float32 > 0 dBFS stereo input attenuated by SoundCheck (-9 dB) survives
     * unclipped through OFF bypass without premature clamping */
    {
        static float in_f32[N * 2];
        for (i = 0; i < N; ++i) {
            in_f32[2 * i] = (float)(1.35 * sin(w * (double)i));
            in_f32[2 * i + 1] = (float)(1.35 * sin(w * (double)i));
        }
        assert(spa_stereo_upmix_reset(&state) == SPA_STEREO_UPMIX_OK);
        spa_stereo_upmix_set_level(&state, SPA_UPMIX_LEVEL_OFF);
        for (i = 0; i + BLOCK <= N; i += BLOCK)
            assert(spa_stereo_upmix_process_gain_f32(&state, in_f32 + 2 * i, BLOCK,
                                                     out_f32 + i * TEST_CHANNELS,
                                                     BLOCK, gains) == SPA_STEREO_UPMIX_OK);
        /* 1.35 * 0.3548134 = 0.4790; if input had clipped at 1.0f first, peak would be 0.3548 */
        {
            float peak_l = 0.0f;
            for (i = N / 2; i < N; ++i) {
                float al = fabsf(out_f32[i * TEST_CHANNELS + SPA_STEREO_UPMIX_CHANNEL_L]);
                if (al > peak_l) peak_l = al;
            }
            assert(peak_l > 0.46f && peak_l < 0.50f);
        }
    }
}

/* Stage 1: mid-eligibility (ei = 0.5) instrument transfer must conserve
 * collinear front+rear power instead of losing ~2.5-3.0 dB via sub += a_e * ei. */
static void test_inst_transfer_conserves_mid_eligibility_power(void)
{
    enum { N = 48000, HOP = 256, BINS = 257 };
    static struct scene_state eng;
    static float in[N * 2], out[(N + 1024) * 6];
    float elig[BINS], prot[BINS];
    struct scene_config cfg;
    const double w = 2.0 * 3.14159265358979323846 * 1000.0 / 48000.0;
    double pin = 0.0, pf = 0.0, pr = 0.0, tot_db, rear_db;
    size_t i, got = 0;

    for (i = 0; i < BINS; ++i) { elig[i] = 0.5f; prot[i] = 0.0f; }
    for (i = 0; i < N; ++i)
        in[2 * i] = in[2 * i + 1] = 0.5f * (float)sin(w * (double)i);

    scene_config_defaults(&cfg);
    cfg.alpha = 0.0f;
    cfg.inst_alpha = 1.0f;
    cfg.inst_attack_ms = 5.0f;
    cfg.surround = 0.0f;
    cfg.wide_pair = 0;
    cfg.bleed_cancel = 0.0f;
    cfg.front_keep_db = 0.0f;
    assert(scene_engine_init(&eng, &cfg) == 0);
    scene_engine_set_mask(&eng, elig, prot, BINS);

    for (i = 0; i < N; i += HOP) {
        const size_t n = (N - i < HOP) ? (N - i) : HOP;
        got += scene_engine_push(&eng, in + 2 * i, n, out + 6 * got, (N + 1024) - got);
    }
    assert(got >= N - 1024);

    for (i = N / 2; i + 1024 < got; ++i) {
        const float *o = out + 6 * i;
        pin += (double)in[2 * (i + 1024)] * in[2 * (i + 1024)] +
               (double)in[2 * (i + 1024) + 1] * in[2 * (i + 1024) + 1];
        pf += (double)o[0] * o[0] + (double)o[1] * o[1];
        pr += (double)o[4] * o[4] + (double)o[5] * o[5];
    }
    tot_db = 10.0 * log10((pf + pr) / pin);
    rear_db = 10.0 * log10(pr / pin);
    assert(fabs(tot_db) < 0.05);                   /* power conserved (was -3.01 dB) */
    assert(rear_db > -6.15 && rear_db < -5.90);    /* rear gain re = 0.5 (-6.02 dB) unchanged */
}

/* Stage 2: bleed_cancel (0.15) must act on post-centre_vocal front L/R so a
 * centred vocal moved to C does not flip J525 busLs (0.7079*L + 1.9953*Ls) anti-phase. */
static void test_bleed_cancel_uses_post_centre_front(void)
{
    enum { N = 24000, HOP = 256, BINS = 257 };
    static struct scene_state eng;
    static float in[N * 2], out[(N + 1024) * 6];
    float elig[BINS], prot[BINS], voc[BINS];
    struct scene_config cfg;
    const double w = 2.0 * 3.14159265358979323846 * 1000.0 / 48000.0;
    double dot_bus_c = 0.0, e_c = 0.0;
    size_t i, got = 0;

    for (i = 0; i < BINS; ++i) { elig[i] = 0.0f; prot[i] = 1.0f; voc[i] = 1.0f; }
    for (i = 0; i < N; ++i)
        in[2 * i] = in[2 * i + 1] = 0.5f * (float)sin(w * (double)i);

    scene_config_defaults(&cfg);
    cfg.surround = 0.0f;
    cfg.bleed_cancel = 0.15f;
    assert(scene_engine_init(&eng, &cfg) == 0);
    scene_engine_set_mask(&eng, elig, prot, BINS);
    scene_engine_set_vocal(&eng, voc, NULL, NULL, BINS, 0.80f);   /* NULL gate rows: inert */

    for (i = 0; i < N; i += HOP) {
        const size_t n = (N - i < HOP) ? (N - i) : HOP;
        got += scene_engine_push(&eng, in + 2 * i, n, out + 6 * got, (N + 1024) - got);
    }
    for (i = N / 2; i < got; ++i) {
        const float *o = out + 6 * i;
        const double bus_ls = 0.707945784 * (double)o[0] + 1.995262315 * (double)o[4];
        dot_bus_c += bus_ls * (double)o[2];
        e_c += (double)o[2] * (double)o[2];
    }
    assert(e_c > 100.0);
    /* Pre-Stage-2 gave bus_ls = (0.7079*0.2 - 1.9953*0.15)*L = -0.158*L (dot < 0);
     * post-centre bleed_cancel gives (0.7079 - 1.9953*0.15)*0.2*L = +0.082*L (dot > 0). */
    assert(dot_bus_c > 0.0);
}

/* Stage 3: when a rear bus overflows while front buses have headroom,
 * kCabinRearShare = 0.85 absorbs most of the reduction in held[1] (rears)
 * rather than squashing L/R/C via held[0]. */
static void test_guard_absorbs_rear_overload_mostly_in_rear(void)
{
    enum { N = 96000, BLOCK = 768 };
    static struct spa_stereo_upmix state;
    static int16_t in[N * 2], out[N * TEST_CHANNELS];
    float gains[BLOCK];
    struct spa_stereo_upmix_config config;
    const double w = 2.0 * 3.14159265358979323846 * 1000.0 / 48000.0;
    size_t i, f;

    for (i = 0; i < N; ++i) {
        in[2 * i] = (int16_t)lrint(28000.0 * sin(w * (double)i));
        in[2 * i + 1] = 0;
    }
    for (i = 0; i < BLOCK; ++i) gains[i] = 1.5f;

    /* TRUE at unity S16 (1.339x rear weight): ~17% excess absorbed 100% in held[1]. */
    make_scene_config(&config, 1);
    config.level = SPA_UPMIX_LEVEL_INTENSE;
    spa_stereo_upmix_config_set_scene_rear_floor_db(&config, 0.0f);
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
    for (f = 0; f < N; f += BLOCK)
        assert(spa_stereo_upmix_process_s16(&state, in + f * 2, BLOCK,
                                            out + f * TEST_CHANNELS, BLOCK) == SPA_STEREO_UPMIX_OK);
    assert_cabin_buses_bounded(out, N);
    assert(state._runtime._guard_reduction[1] > 0.15f);
    assert(state._runtime._guard_reduction[0] == 0.0f);

    /* TRUE under >35% rear-bus overload (+3.5 dB programme gain while front L=0 has headroom). */
    assert(spa_stereo_upmix_init(&state, &config) == SPA_STEREO_UPMIX_OK);
    for (f = 0; f < N; f += BLOCK)
        assert(spa_stereo_upmix_process_gain_s16(&state, in + f * 2, BLOCK,
                                                 out + f * TEST_CHANNELS, BLOCK, gains) == SPA_STEREO_UPMIX_OK);
    assert_cabin_buses_bounded(out, N);
    assert(state._runtime._guard_reduction[1] > 0.35f);
    assert(state._runtime._guard_reduction[0] * 3.0f < state._runtime._guard_reduction[1]);
}

/* Stage 4: INTENSE bounds per-bin front Side (L-R) subtraction at 1 - front_side_keep
 * while costing minimal rear energy and leaving NORMAL untouched. */
/* A centred 750 Hz lead (protected) with a 1500 Hz instrument (eligible) at pan gain `pan` in R.
 * Returns the instrument's complex amplitude in the front L and R over the last quarter. */
static void front_width_case(double pan, float keep, int level, int16_t *out,
                             double *l_re, double *l_im, double *r_re, double *r_im)
{
    enum { N = 96000, BLOCK = 768 };
    static struct spa_stereo_upmix st;
    static int16_t in[N * 2];
    struct spa_stereo_upmix_config cfg;
    const double w0 = 2.0 * 3.14159265358979323846 * 750.0 / 48000.0;
    const double w1 = 2.0 * 3.14159265358979323846 * 1500.0 / 48000.0;
    float elig[257], prot[257];
    size_t i, f;

    for (i = 0; i < 257; ++i) {
        const int is_lead = (double)i * 48000.0 / 512.0 < 1050.0;
        elig[i] = is_lead ? 0.0f : 1.0f;
        prot[i] = is_lead ? 1.0f : 0.0f;
    }
    for (i = 0; i < N; ++i) {
        const double lead = 9000.0 * sin(w0 * (double)i), inst = 7000.0 * sin(w1 * (double)i);
        in[2 * i]     = (int16_t)lrint(lead + inst);
        in[2 * i + 1] = (int16_t)lrint(lead + pan * inst);
    }
    make_scene_config(&cfg, 0);
    spa_stereo_upmix_config_set_vehicle_scene(&cfg);
    spa_stereo_upmix_config_set_scene_rear_floor_db(&cfg, 0.0f);
    spa_stereo_upmix_config_set_scene_front_side_keep(&cfg, keep);
    cfg.level = level;
    assert(spa_stereo_upmix_init(&st, &cfg) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_scene_set_mask(&st, elig, prot, 257) == SPA_STEREO_UPMIX_OK);
    for (f = 0; f < N; f += BLOCK)
        assert(spa_stereo_upmix_process_s16(&st, in + f * 2, BLOCK, out + f * TEST_CHANNELS, BLOCK) == SPA_STEREO_UPMIX_OK);
    *l_re = *l_im = *r_re = *r_im = 0.0;
    for (i = N * 3 / 4; i < N; ++i) {            /* 24000 frames: whole periods of 1500 Hz, and of 750 Hz */
        const double c = cos(w1 * (double)i), sn = sin(w1 * (double)i);
        *l_re += out[i * TEST_CHANNELS] * c;     *l_im += out[i * TEST_CHANNELS] * sn;
        *r_re += out[i * TEST_CHANNELS + 1] * c; *r_im += out[i * TEST_CHANNELS + 1] * sn;
    }
}

/* INTENSE keeps the front's width where a part gives up more of its difference than of its sum, and
 * leaves a part that goes whole alone: bounding the difference only turned a left-only instrument into
 * an inverted copy in the front R.  NORMAL ignores the setting. */
static void test_intense_keeps_front_width_and_leaves_normal_exact(void)
{
    enum { N = 96000 };
    static int16_t a[N * TEST_CHANNELS], b[N * TEST_CHANNELS];
    double lr, li, rr, ri, lr0, li0, rr0, ri0, side, side0, l_amp;

    front_width_case(0.0, 0.0f, SPA_UPMIX_LEVEL_NORMAL, a, &lr, &li, &rr, &ri);
    front_width_case(0.0, 0.5f, SPA_UPMIX_LEVEL_NORMAL, b, &lr, &li, &rr, &ri);
    assert(memcmp(a, b, sizeof(a)) == 0);

    /* hard left: what the front R holds of the instrument stays 30 dB under the front L, never inverted in */
    front_width_case(0.0, 0.5f, SPA_UPMIX_LEVEL_INTENSE, a, &lr, &li, &rr, &ri);
    l_amp = sqrt(lr * lr + li * li);
    assert(sqrt(rr * rr + ri * ri) < 0.032 * (l_amp > 1.0 ? l_amp : 1.0) + 24000.0);

    /* half left (R at 0.4): a solo coherent place leaves whole, keeping its difference and phase */
    front_width_case(0.4, 0.0f, SPA_UPMIX_LEVEL_INTENSE, a, &lr0, &li0, &rr0, &ri0);
    front_width_case(0.4, 0.5f, SPA_UPMIX_LEVEL_INTENSE, b, &lr, &li, &rr, &ri);
    side0 = (lr0 - rr0) * (lr0 - rr0) + (li0 - ri0) * (li0 - ri0);
    side = (lr - rr) * (lr - rr) + (li - ri) * (li - ri);
    assert(side >= 0.98 * side0);
    assert(lr * rr + li * ri >= 0.0);

    /* two-source unmix bin (centred source in quadrature + admitted left object at 1500 Hz):
     * unmix subtracts Side while leaving Mid in front, so front_side_keep=0.5 must retain
     * substantially more front Side energy (> +10 dB) than front_side_keep=0. */
    {
        enum { N2 = 144000, BLOCK2 = 768 };
        static struct spa_stereo_upmix st;
        static int16_t in2[N2 * 2], out2[N2 * TEST_CHANNELS];
        struct spa_stereo_upmix_config cfg;
        const double w1 = 2.0 * 3.14159265358979323846 * 1500.0 / 48000.0;
        double e_side[2] = { 0.0, 0.0 };
        size_t i, f;
        int pass;

        for (i = 0; i < N2; ++i) {
            const double mid_q = 7000.0 * cos(w1 * (double)i);
            const double obj_l = 8000.0 * sin(w1 * (double)i);
            in2[2 * i + 0] = (int16_t)lrint(mid_q + obj_l);
            in2[2 * i + 1] = (int16_t)lrint(mid_q);
        }
        for (pass = 0; pass < 2; ++pass) {
            make_scene_config(&cfg, 0);
            spa_stereo_upmix_config_set_vehicle_scene(&cfg);
            spa_stereo_upmix_config_set_scene_rear_floor_db(&cfg, 0.0f);
            spa_stereo_upmix_config_set_scene_front_side_keep(&cfg, pass ? 0.5f : 0.0f);
            cfg.level = SPA_UPMIX_LEVEL_INTENSE;
            assert(spa_stereo_upmix_init(&st, &cfg) == SPA_STEREO_UPMIX_OK);
            for (f = 0; f < N2; f += BLOCK2) {
                size_t chunk = (N2 - f < BLOCK2) ? (N2 - f) : BLOCK2;
                assert(spa_stereo_upmix_process_s16(&st, in2 + f * 2, chunk,
                                                    out2 + f * TEST_CHANNELS, chunk) == SPA_STEREO_UPMIX_OK);
            }
            for (i = N2 * 3u / 4u; i < N2; ++i) {
                const double d = 0.5 * ((double)out2[i * TEST_CHANNELS] - (double)out2[i * TEST_CHANNELS + 1]);
                e_side[pass] += d * d;
            }
        }
        printf("front width, 2-source unmix at 1500 Hz: side %+.2f dB with front_side_keep=0.5\n",
               10.0 * log10((e_side[1] + 1.0) / (e_side[0] + 1.0)));
        assert(e_side[1] > 10.0 * e_side[0]);
    }
}

/* Stage 5: causal complementary 2.5 ms phase walk keeps rear 2-5 ms pre-echo
 * well below -30 dB ahead of a sharp broadband hit (was ~-25 dB with +-3 ms symmetric walk). */
static void test_rear_preecho_bounded_before_hit(void)
{
    enum { N = 48000, BLOCK = 768, ONSET = 24000, BURST = 2880 };
    static struct spa_stereo_upmix state;
    static int16_t in[N * 2], out[N * TEST_CHANNELS];
    struct spa_stereo_upmix_config cfg;
    uint32_t seed = UINT32_C(0x50524535);
    double pre_rear = 0.0, body_front = 0.0, pre_db;
    size_t p, i, f;

    make_scene_config(&cfg, 0);
    spa_stereo_upmix_config_set_vehicle_scene(&cfg);
    spa_stereo_upmix_config_set_scene_rear_floor_db(&cfg, 0.0f);
    cfg.level = SPA_UPMIX_LEVEL_INTENSE;

    /* Average over 8 hop-phase offsets (32 samples = 256/8) as in the pre-echo harness */
    for (p = 0; p < 8; ++p) {
        const size_t hit = ONSET + p * 32u;
        const size_t out_hit = hit + SPA_SCENE_LATENCY_FRAMES;

        memset(in, 0, sizeof(in));
        for (i = 0; i < BURST; ++i) {
            const int16_t s = (int16_t)(((int32_t)(test_prng(&seed) >> 16) - 32768) / 4);
            in[2 * (hit + i)] = in[2 * (hit + i) + 1] = s;
        }
        assert(spa_stereo_upmix_init(&state, &cfg) == SPA_STEREO_UPMIX_OK);
        for (f = 0; f < N; f += BLOCK) {
            size_t chunk = (N - f < BLOCK) ? (N - f) : BLOCK;
            assert(spa_stereo_upmix_process_s16(&state, in + f * 2, chunk,
                                                out + f * TEST_CHANNELS, chunk) == SPA_STEREO_UPMIX_OK);
        }
        /* 2..5 ms before the hit (96..240 samples ahead of out_hit) vs steady burst front */
        for (i = out_hit - 240u; i < out_hit - 96u; ++i) {
            const int16_t *o = out + i * TEST_CHANNELS;
            pre_rear += ((double)o[4] * o[4] + (double)o[5] * o[5]) / 144.0;
        }
        for (i = out_hit + 240u; i < out_hit + 2400u; ++i) {
            const int16_t *o = out + i * TEST_CHANNELS;
            body_front += ((double)o[0] * o[0] + (double)o[1] * o[1] + (double)o[2] * o[2]) / 2160.0;
        }
    }
    pre_db = 10.0 * log10(pre_rear / (body_front + 1e-12));
    assert(pre_db < -30.0);
}

/* Rear floor: 10 dB by default, INTENSE only; 0 turns it off.  Its fill is causally delayed (>= 11 ms, zero pre-echo),
 * decorrelated between Ls and Rs even on mono input, silent behind a confident
 * solo vocal (no cap parking), and yields to cabin_guard on loud masters. */
static void test_rear_floor_decorrelates_delays_and_yields_to_guard(void)
{
    enum { N = 96000, BLOCK = 768, ONSET = 24000 };
    static struct spa_stereo_upmix st_off, st_on;
    static struct scene_mask_weights blob;
    static int16_t in[N * 2], out_off[N * TEST_CHANNELS], out_on[N * TEST_CHANNELS];
    struct spa_stereo_upmix_config cfg_off, cfg_on;
    uint32_t seed = UINT32_C(0x464c5236);
    double early_e = 0.0, body_l = 0.0, body_r = 0.0, body_lr = 0.0, corr;
    size_t i, f, out_hit;

    /* 1. The default is 10 dB and the vehicle settings keep it; 0 is off. */
    spa_stereo_upmix_default_config(&cfg_off);
    assert(cfg_off.scene_rear_floor_db == 10.0f);
    spa_stereo_upmix_config_set_vehicle_scene(&cfg_off);
    assert(cfg_off.scene_rear_floor_db == 10.0f);
    spa_stereo_upmix_config_set_scene_rear_floor_db(&cfg_off, 0.0f);
    assert(cfg_off.scene_rear_floor_db == 0.0f);

    /* 2. Mono midband burst after silence: added fill arrives >= 11 ms after the
     * front onset (zero pre-echo / fusion-window energy) and decorrelates Ls/Rs. */
    memset(&blob, 0, sizeof(blob));
    memcpy(blob.magic, SMASK_MAGIC, sizeof(blob.magic));
    blob.ch = SMASK_CH; blob.hidden = SMASK_HID; blob.n_out = SMASK_OUT;
    for (i = 0; i < SMASK_FEAT; ++i) blob.feat_std[i] = 1.0f;

    memset(in, 0, sizeof(in));
    {
        double lp = 0.0, hp_prev = 0.0;
        for (i = ONSET; i < N; ++i) {
            const double raw = ((double)(int32_t)(test_prng(&seed) >> 16) - 32768.0) / 8.0;
            const double hp = raw - hp_prev;
            hp_prev = 0.96 * hp_prev + 0.04 * raw;
            lp += 0.35 * (hp - lp);
            in[2 * i] = in[2 * i + 1] = (int16_t)lrint(lp);
        }
    }
    make_scene_config(&cfg_off, 1);
    spa_stereo_upmix_config_set_scene_mask_blob(&cfg_off, &blob, sizeof(blob));
    cfg_off.level = SPA_UPMIX_LEVEL_INTENSE;
    cfg_on = cfg_off;
    spa_stereo_upmix_config_set_scene_rear_floor_db(&cfg_on, 8.0f);

    assert(spa_stereo_upmix_init(&st_off, &cfg_off) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_init(&st_on, &cfg_on) == SPA_STEREO_UPMIX_OK);
    for (f = 0; f < N; f += BLOCK) {
        assert(spa_stereo_upmix_process_s16(&st_off, in + f * 2, BLOCK,
                                            out_off + f * TEST_CHANNELS, BLOCK) == SPA_STEREO_UPMIX_OK);
        assert(spa_stereo_upmix_process_s16(&st_on, in + f * 2, BLOCK,
                                            out_on + f * TEST_CHANNELS, BLOCK) == SPA_STEREO_UPMIX_OK);
    }
    out_hit = ONSET + SPA_SCENE_LATENCY_FRAMES;
    /* Before +11.0 ms (528 samples after out_hit), including the 2-5 ms pre-echo window,
     * the floor delay lines hold only pre-onset silence so out_on == out_off in Ls/Rs. */
    for (i = out_hit - 240u; i < out_hit + 528u; ++i) {
        const double dl = (double)out_on[i * TEST_CHANNELS + 4] - (double)out_off[i * TEST_CHANNELS + 4];
        const double dr = (double)out_on[i * TEST_CHANNELS + 5] - (double)out_off[i * TEST_CHANNELS + 5];
        early_e += dl * dl + dr * dr;
    }
    for (i = N / 2; i < N; ++i) {
        const double dl = (double)out_on[i * TEST_CHANNELS + 4] - (double)out_off[i * TEST_CHANNELS + 4];
        const double dr = (double)out_on[i * TEST_CHANNELS + 5] - (double)out_off[i * TEST_CHANNELS + 5];
        body_l += dl * dl;
        body_r += dr * dr;
        body_lr += dl * dr;
    }
    assert(body_l > 1.0e6 && body_r > 1.0e6);
    assert(early_e == 0.0);
    corr = body_lr / sqrt(body_l * body_r);
    assert(fabs(corr) < 0.15);

    /* 3. Confident solo vocal (vocal posterior ~0.99): floor gain stays unparked (~0). */
    blob.head_b[0] = 5.0f;
    spa_stereo_upmix_config_set_scene_mask_blob(&cfg_on, &blob, sizeof(blob));
    assert(spa_stereo_upmix_init(&st_on, &cfg_on) == SPA_STEREO_UPMIX_OK);
    for (f = 0; f < N; f += BLOCK)
        assert(spa_stereo_upmix_process_s16(&st_on, in + f * 2, BLOCK,
                                            out_on + f * TEST_CHANNELS, BLOCK) == SPA_STEREO_UPMIX_OK);
    assert(st_on._runtime._floor_gain < 0.05f);

    /* 4. Loud accompanied passage where cabin_guard binds: enabling floor_db = 10 dB
     * yields to the guard without increasing linked front ducking (held[0]). */
    blob.head_b[0] = 0.0f;
    for (i = 0; i < N; ++i) {
        const double s1 = 22000.0 * sin(2.0 * 3.14159265358979323846 * 440.0 * (double)i / 48000.0);
        const double s2 = 8000.0 * sin(2.0 * 3.14159265358979323846 * 1320.0 * (double)i / 48000.0);
        in[2 * i]     = (int16_t)lrint(s1 + s2);
        in[2 * i + 1] = (int16_t)lrint(s1 + 0.5 * s2);
    }
    spa_stereo_upmix_config_set_scene_mask_blob(&cfg_off, &blob, sizeof(blob));
    cfg_on = cfg_off;
    spa_stereo_upmix_config_set_scene_rear_floor_db(&cfg_on, 10.0f);
    assert(spa_stereo_upmix_init(&st_off, &cfg_off) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_init(&st_on, &cfg_on) == SPA_STEREO_UPMIX_OK);
    for (f = 0; f < N; f += BLOCK) {
        assert(spa_stereo_upmix_process_s16(&st_off, in + f * 2, BLOCK,
                                            out_off + f * TEST_CHANNELS, BLOCK) == SPA_STEREO_UPMIX_OK);
        assert(spa_stereo_upmix_process_s16(&st_on, in + f * 2, BLOCK,
                                            out_on + f * TEST_CHANNELS, BLOCK) == SPA_STEREO_UPMIX_OK);
    }
    assert_cabin_buses_bounded(out_on, N);
    assert(st_on._runtime._guard_reduction[0] <= st_off._runtime._guard_reduction[0] + 0.005f);
}

/* Rule 1: subwoofer excursion bound follows the <65 Hz low band from
 * spa_upmix_lfe_normalized(), not broadband midrange guitars, while still
 * bounding physical <65 Hz excursion on loud bass. */
static void test_sub_bound_follows_low_band_not_broadband_guitars(void)
{
    enum { N = 96000, BLOCK = 768 };
    static struct spa_stereo_upmix st_ref, st_mix, st_sub;
    static struct scene_mask_weights blob;
    static int16_t in_bass[N * 2], in_mix[N * 2], in_loud_sub[N * 2];
    static int16_t out_ref[N * TEST_CHANNELS], out_mix[N * TEST_CHANNELS];
    static int16_t out_sub[N * TEST_CHANNELS];
    float gains_mix[BLOCK], gains_sub[BLOCK];
    struct spa_stereo_upmix_config cfg;
    const double wb = 2.0 * 3.14159265358979323846 * 40.0 / 48000.0;
    const double wg1 = 2.0 * 3.14159265358979323846 * 440.0 / 48000.0;
    const double wg2 = 2.0 * 3.14159265358979323846 * 660.0 / 48000.0;
    const double wg3 = 2.0 * 3.14159265358979323846 * 880.0 / 48000.0;
    int max_diff = 0;
    size_t i, f;

    memset(&blob, 0, sizeof(blob));
    memcpy(blob.magic, SMASK_MAGIC, sizeof(blob.magic));
    blob.ch = SMASK_CH; blob.hidden = SMASK_HID; blob.n_out = SMASK_OUT;
    for (i = 0; i < SMASK_FEAT; ++i) blob.feat_std[i] = 1.0f;
    blob.head_b[1] = 5.0f;   /* confident drum/bass for full LFE assist */
    blob.head_b[2] = 5.0f;

    for (i = 0; i < BLOCK; ++i) {
        gains_mix[i] = 1.04f;
        gains_sub[i] = 1.25f;
    }
    for (i = 0; i < N; ++i) {
        const double bass = 18000.0 * sin(wb * (double)i);
        const double g_mid = 9000.0 * sin(wg1 * (double)i);
        in_bass[2 * i] = in_bass[2 * i + 1] = (int16_t)lrint(bass);
        in_mix[2 * i]     = (int16_t)lrint(bass + g_mid + 5000.0 * sin(wg2 * (double)i));
        in_mix[2 * i + 1] = (int16_t)lrint(bass + g_mid + 5000.0 * sin(wg3 * (double)i));
        in_loud_sub[2 * i] = in_loud_sub[2 * i + 1] = (int16_t)lrint(25000.0 * sin(wb * (double)i));
    }

    make_scene_config(&cfg, 1);
    cfg.lfe_gain_q15 = SPA_STEREO_UPMIX_LFE_Q15_MAX;
    spa_stereo_upmix_config_set_scene_mask_blob(&cfg, &blob, sizeof(blob));
    assert(spa_stereo_upmix_init(&st_ref, &cfg) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_init(&st_mix, &cfg) == SPA_STEREO_UPMIX_OK);

    for (f = 0; f < N; f += BLOCK) {
        assert(spa_stereo_upmix_process_gain_s16(&st_ref, in_bass + f * 2, BLOCK,
                                                 out_ref + f * TEST_CHANNELS, BLOCK, gains_mix) == SPA_STEREO_UPMIX_OK);
        assert(spa_stereo_upmix_process_gain_s16(&st_mix, in_mix + f * 2, BLOCK,
                                                 out_mix + f * TEST_CHANNELS, BLOCK, gains_mix) == SPA_STEREO_UPMIX_OK);
    }
    assert_cabin_buses_bounded(out_mix, N);
    assert(st_mix._runtime._guard_reduction[0] == 0.0f);

    for (i = N / 2; i < N; ++i) {
        const int ref_lfe = out_ref[i * TEST_CHANNELS + SPA_STEREO_UPMIX_CHANNEL_LFE];
        const int dt = abs((int)out_mix[i * TEST_CHANNELS + SPA_STEREO_UPMIX_CHANNEL_LFE] - ref_lfe);
        if (dt > max_diff) max_diff = dt;
    }
    /* The <65 Hz sub bound ignores the 440-880 Hz guitars: LFE matches bass-only. */
    assert(max_diff < 250);

    /* Real <65 Hz sub overload (35 Hz L+R + LFE > 32275 while front buses stay < 32267):
     * TRUE clamps LFE cleanly to bound <65 Hz sub excursion with zero linked mix ducking. */
    {
        const double w35 = 2.0 * 3.14159265358979323846 * 35.0 / 48000.0;
        float gains_half[BLOCK];
        uint64_t e_half, e_loud;

        for (i = 0; i < BLOCK; ++i) {
            gains_half[i] = 0.60f;
            gains_sub[i] = 1.20f;
        }
        for (i = 0; i < N; ++i)
            in_loud_sub[2 * i] = in_loud_sub[2 * i + 1] = (int16_t)lrint(27500.0 * sin(w35 * (double)i));

        make_scene_config(&cfg, 1);
        cfg.lfe_gain_q15 = SPA_STEREO_UPMIX_LFE_Q15_MAX;
        spa_stereo_upmix_config_set_scene_mask_blob(&cfg, &blob, sizeof(blob));
        assert(spa_stereo_upmix_init(&st_ref, &cfg) == SPA_STEREO_UPMIX_OK);
        assert(spa_stereo_upmix_init(&st_sub, &cfg) == SPA_STEREO_UPMIX_OK);
        for (f = 0; f < N; f += BLOCK) {
            assert(spa_stereo_upmix_process_gain_s16(&st_ref, in_loud_sub + f * 2, BLOCK,
                                                     out_ref + f * TEST_CHANNELS, BLOCK, gains_half) == SPA_STEREO_UPMIX_OK);
            assert(spa_stereo_upmix_process_gain_s16(&st_sub, in_loud_sub + f * 2, BLOCK,
                                                     out_sub + f * TEST_CHANNELS, BLOCK, gains_sub) == SPA_STEREO_UPMIX_OK);
            /* Exact per-block check on the active <65 Hz sub excursion bound at block end. */
            if (f >= N / 2) {
                const int16_t *last = out_sub + (f + BLOCK - 1) * TEST_CHANNELS;
                const double sub_lr_end = 0.398107171 * (double)st_sub._runtime._lfe_bus_lr *
                    ((double)st_sub.config.front_gain_q15 / 32768.0) * 1.20;
                assert(fabs(sub_lr_end + 1.412537545 * (double)last[3]) <= 32275.5);
            }
        }
        assert_cabin_buses_bounded(out_sub, N);
        assert(st_sub._runtime._guard_reduction[0] == 0.0f);
        e_half = channel_energy(out_ref + (N / 2) * TEST_CHANNELS, SPA_STEREO_UPMIX_CHANNEL_LFE, 0);
        e_loud = channel_energy(out_sub + (N / 2) * TEST_CHANNELS, SPA_STEREO_UPMIX_CHANNEL_LFE, 0);
        /* Without <65 Hz sub excursion clamping, 2x gain would produce 4x LFE energy. */
        assert((double)e_loud < 3.4 * (double)e_half);
    }
}

/* Rule 2: a rear peak over the pure Ls/Rs MOST channel rail is caught inside
 * the rear stage (held[1]) and never reaches the linked stage (held[0]), even
 * when anti-phase front/rear cancellation keeps bus 4..7 below 32267. */
static void test_rear_rail_peak_never_reaches_linked_stage(void)
{
    int16_t s[6] = { -30000, 12000, 0, 0, 32700, -15000 };

    /* |0.475*(-30000) + 1.339*32700| = 29535 < 32267 and
     * |0.319*(-30000) + 1.268*32700| = 31894 < 32267, yet |Ls| = 32700 > 32275. */
    spa_stereo_upmix_test_guard_s16(s, 0);
    assert_cabin_buses_bounded(s, 1);
    assert(s[0] == -30000);   /* front L untouched: linked stage did not fire */
    assert(s[1] == 12000);    /* front R untouched */
    assert(s[4] <= 32267);    /* Ls clamped to rail inside rear stage */

    {
        enum { N = 96000, BLOCK = 768 };
        static struct spa_stereo_upmix st;
        static int16_t in[N * 2], out[N * TEST_CHANNELS];
        float gains_warm[BLOCK], gains_hot[BLOCK];
        struct spa_stereo_upmix_config cfg;
        const double w = 2.0 * 3.14159265358979323846 * 1000.0 / 48000.0;
        size_t i, f;

        for (i = 0; i < BLOCK; ++i) {
            gains_warm[i] = 1.0f;
            gains_hot[i] = 1.14f;
        }
        for (i = 0; i < N; ++i) {
            in[2 * i] = (int16_t)lrint(28000.0 * sin(w * (double)i));
            in[2 * i + 1] = 0;
        }
        /* Hard-left 1 kHz tone boosted past the 32275 Ls channel rail once the
         * scene has captured it: held[1] catches the rear peak and held[0] stays 0. */
        make_scene_config(&cfg, 0);
        cfg.level = SPA_UPMIX_LEVEL_INTENSE;
        spa_stereo_upmix_config_set_scene_rear_floor_db(&cfg, 0.0f);
        assert(spa_stereo_upmix_init(&st, &cfg) == SPA_STEREO_UPMIX_OK);
        for (f = 0; f < N; f += BLOCK)
            assert(spa_stereo_upmix_process_gain_s16(
                       &st, in + f * 2, BLOCK, out + f * TEST_CHANNELS, BLOCK,
                       f < 12u * BLOCK ? gains_warm : gains_hot) == SPA_STEREO_UPMIX_OK);
        assert_cabin_buses_bounded(out, N);
        assert(st._runtime._guard_reduction[1] > 0.25f);
        assert(st._runtime._guard_reduction[0] == 0.0f);
    }
}

/* Rule 3: phantom-centre spillover triggers on J525 bus 2 (0.404(L+R) + 0.718 C)
 * even when |C| <= lim and bus 0/1 <= lim, avoiding whole-mix linked ducking. */
static void test_centre_spill_triggers_on_bus2(void)
{
    /* |C| = 30000 <= 32267, bus0/1 = 0.836*15000 + 0.527*30000 = 28350 <= 32267,
     * yet bus2 = 0.404*30000 + 0.718*30000 = 33660 > 32275. */
    int16_t s[6] = { 15000, 15000, 30000, 0, 0, 0 };

    spa_stereo_upmix_test_guard_s16(s, 0);
    assert_cabin_buses_bounded(s, 1);
    assert(s[0] > 15000 && s[1] > 15000);   /* C spilled into L+R */
    assert(s[2] < 30000);

    {
        enum { N = 48000, BLOCK = 768 };
        static struct spa_stereo_upmix st;
        static struct scene_mask_weights blob;
        static int16_t in[N * 2], out[N * TEST_CHANNELS];
        struct spa_stereo_upmix_config cfg;
        const double w = 2.0 * 3.14159265358979323846 * 440.0 / 48000.0;
        size_t i, f;

        memset(&blob, 0, sizeof(blob));
        memcpy(blob.magic, SMASK_MAGIC, sizeof(blob.magic));
        blob.ch = SMASK_CH; blob.hidden = SMASK_HID; blob.n_out = SMASK_OUT;
        for (i = 0; i < SMASK_FEAT; ++i) blob.feat_std[i] = 1.0f;
        blob.head_b[0] = 5.0f;   /* confident lead vocal */
        for (i = 0; i < N; ++i)
            in[2 * i] = in[2 * i + 1] = (int16_t)lrint(26200.0 * sin(w * (double)i));

        /* Pure S16 -1.94 dBFS mono vocal with scene_centre = 0.50 keeps |C| well
         * below 32267 while power-preserving L+R + C pushes bus 2 past 32275:
         * the bus-2 spillover fires (held[2] ~ 0.29) with zero linked ducking. */
        make_scene_config(&cfg, 0);
        spa_stereo_upmix_config_set_scene_mask_blob(&cfg, &blob, sizeof(blob));
        spa_stereo_upmix_config_set_scene_centre(&cfg, 0.50f);
        assert(spa_stereo_upmix_init(&st, &cfg) == SPA_STEREO_UPMIX_OK);

        for (f = 0; f < N; f += BLOCK) {
            size_t chunk = (N - f < BLOCK) ? (N - f) : BLOCK;
            assert(spa_stereo_upmix_process_s16(&st, in + f * 2, chunk,
                                                out + f * TEST_CHANNELS, chunk) == SPA_STEREO_UPMIX_OK);
        }
        assert_cabin_buses_bounded(out, N);
        assert(st._runtime._guard_reduction[2] == 0.0f);   /* cap prevents this partial-move overload */
        assert(st._runtime._guard_reduction[0] == 0.0f);   /* zero linked mix ducking */
    }
}

/* A track change ends the centre trim: a calm next song has its voice in C from
 * its start, not after the last song's 10 s wait; without a track change the
 * wait holds; a loud next song takes the move back again. */
static void test_track_change_ends_the_centre_trim_wait(void)
{
    enum { BLOCK = 768, LOUD = 188 * BLOCK, NEXT = 250 * BLOCK };   /* 3 s loud, 4 s of the next song */
    static struct spa_stereo_upmix st;
    static struct scene_mask_weights blob;
    static int16_t in[BLOCK * 2], out[BLOCK * TEST_CHANNELS];
    struct spa_stereo_upmix_config cfg;
    const double w = 2.0 * 3.14159265358979323846 * 1000.0 / 48000.0;
    float cs[3];
    size_t i, f;
    int pass;   /* 0: calm song, no track change; 1: calm song after a track change; 2: loud song after one */

    memset(&blob, 0, sizeof(blob));
    memcpy(blob.magic, SMASK_MAGIC, sizeof(blob.magic));
    blob.ch = SMASK_CH; blob.hidden = SMASK_HID; blob.n_out = SMASK_OUT;
    for (i = 0; i < SMASK_FEAT; ++i) blob.feat_std[i] = 1.0f;
    blob.head_b[0] = 5.0f;

    for (pass = 0; pass < 3; ++pass) {
        make_scene_config(&cfg, 0);
        spa_stereo_upmix_config_set_scene_mask_blob(&cfg, &blob, sizeof(blob));
        spa_stereo_upmix_config_set_scene_centre(&cfg, 0.50f);
        assert(spa_stereo_upmix_init(&st, &cfg) == SPA_STEREO_UPMIX_OK);
        for (f = 0; f < LOUD + NEXT; f += BLOCK) {
            /* the loud song ends 0.25 s before the change: what the latency still holds of it is not the next song */
            const double amp = f + 12000 >= LOUD && f < LOUD ? 0.0 : (f < LOUD || pass == 2) ? 30000.0 : 7500.0;

            if (f == LOUD) {
                assert(st._runtime._scene.centre_scale == 1.0f); /* no self-induced trim */
                /* Inject a previously parked state to retain track-change recovery
                 * coverage independently of the obsolete power-law overload. */
                st._runtime._centre_trim = 1.0f;
                st._runtime._centre_quiet = 0.0f;
                st._runtime._scene.centre_scale = 0.0f;
                if (pass) assert(spa_stereo_upmix_scene_track_change(&st) == SPA_STEREO_UPMIX_OK);
            }
            for (i = 0; i < BLOCK; ++i)
                in[2 * i] = in[2 * i + 1] = (int16_t)lrint(amp * sin(w * (double)(f + i)));
            assert(spa_stereo_upmix_process_s16(&st, in, BLOCK, out, BLOCK) == SPA_STEREO_UPMIX_OK);
        }
        cs[pass] = st._runtime._scene.centre_scale;
    }
    assert(cs[0] < 0.05f);   /* same song: still waiting out its 10 s of calm */
    assert(cs[1] == 1.0f);   /* new calm song: the voice is in C */
    assert(cs[2] == 1.0f);   /* cap also keeps the new loud song on C */
}

/* The section gate on the centre move (GUITAR round): a synthetic "guitar wall"
 * (the net posts high "other" and an inflated ownership sum - the teachers put
 * distorted-guitar body into their vocal stems, so a wall hedges) shuts the gate
 * after its 3 s latch and holds the centred tone phantom: C exactly empty, the
 * tone kept whole on front L/R.  A clean "voice" row (high voc, dif positive)
 * never shuts it - the conjunction, not either signal alone.  scene_centre_gate
 * = 0 (renderer --gate 0) disables the gate: the wall moves as before the gate
 * existed and gate_g stays exactly 1. */
static void test_centre_gate_holds_a_wall_phantom_and_leaves_a_voice_on_c(void)
{
    enum { N = 288000, BLOCK = 768, TAIL = 48000 };   /* 6 s, last 1 s judged */
    static struct spa_stereo_upmix st;
    static struct scene_mask_weights blob;
    static int16_t in[N * 2], out[N * TEST_CHANNELS];
    struct spa_stereo_upmix_config cfg;
    const double w = 2.0 * 3.14159265358979323846 * 1000.0 / 48000.0;
    int pass;

    for (size_t i = 0; i < N; ++i)
        in[2 * i] = in[2 * i + 1] = (int16_t)lrint(6000.0 * sin(w * (double)i));

    for (pass = 0; pass < 3; ++pass) {
        double c = 0.0, lr = 0.0;
        size_t i, f;

        memset(&blob, 0, sizeof(blob));
        memcpy(blob.magic, SMASK_MAGIC, sizeof(blob.magic));
        blob.ch = SMASK_CH; blob.hidden = SMASK_HID; blob.n_out = SMASK_OUT;
        for (i = 0; i < SMASK_FEAT; ++i) blob.feat_std[i] = 1.0f;
        if (pass == 0) {         /* the wall: other 0.99 over voc 0.50, sum 2.74 */
            blob.head_b[0] = 0.0f;   /* voc */
            blob.head_b[1] = 0.5f;   /* drum core */
            blob.head_b[2] = 0.5f;   /* bass */
            blob.head_b[3] = 5.0f;   /* other: dif -0.49, sum 2.74 -> both shut conditions */
        } else {
            blob.head_b[0] = 5.0f;   /* the voice: dif +0.49 -> the latch never arms */
        }

        make_scene_config(&cfg, 0);
        spa_stereo_upmix_config_set_scene_mask_blob(&cfg, &blob, sizeof(blob));
        if (pass == 2) spa_stereo_upmix_config_set_scene_centre_gate(&cfg, 0.0f);
        assert(spa_stereo_upmix_init(&st, &cfg) == SPA_STEREO_UPMIX_OK);
        for (f = 0; f + BLOCK <= N; f += BLOCK)
            assert(spa_stereo_upmix_process_s16(&st, in + f * 2, BLOCK,
                                                out + f * TEST_CHANNELS, BLOCK) == SPA_STEREO_UPMIX_OK);
        for (i = N - TAIL; i < N; ++i) {
            const double l = out[i * TEST_CHANNELS + 0], r = out[i * TEST_CHANNELS + 1];

            lr += l * l + r * r;
            c += (double)out[i * TEST_CHANNELS + 2] * out[i * TEST_CHANNELS + 2];
        }
        if (pass == 0) {
            assert(st._runtime._scene.gate_state == 0);   /* the latch shut ... */
            assert(st._runtime._scene.gate_g == 0.0f);    /* ... and faded fully out */
            assert(c == 0.0);                             /* the centred tone stayed phantom */
        } else if (pass == 1) {
            assert(st._runtime._scene.gate_state == 1);   /* a voice never shuts it */
            assert(st._runtime._scene.gate_g == 1.0f);
            assert(c > 0.35 * (lr + c));                  /* C as before the gate existed */
        } else {
            assert(st._runtime._scene.gate_state == 1);   /* disabled: never armed */
            assert(st._runtime._scene.gate_g == 1.0f);
            assert(c > 0.35 * (lr + c));                  /* the wall moves as before the gate */
        }
    }
}

/* The gate's state belongs to one song: a track change re-opens the latch and
 * clears the EMAs (the next song starts un-gated and re-seeds from its own first
 * control - the same wall shuts it again from scratch), and a fresh stream
 * (reset(); a wake from OFF re-arms the engine through the same
 * scene_engine_reset_state) leaves it open and empty. */
static void test_centre_gate_state_resets_on_track_change_and_reset(void)
{
    enum { N = 240000, BLOCK = 768 };   /* 5 s: 3 s latch + most of the 1.5 s fade */
    static struct spa_stereo_upmix st;
    static struct scene_mask_weights blob;
    static int16_t in[N * 2], out[N * TEST_CHANNELS];
    struct spa_stereo_upmix_config cfg;
    const double w = 2.0 * 3.14159265358979323846 * 1000.0 / 48000.0;
    size_t i, f;

    memset(&blob, 0, sizeof(blob));
    memcpy(blob.magic, SMASK_MAGIC, sizeof(blob.magic));
    blob.ch = SMASK_CH; blob.hidden = SMASK_HID; blob.n_out = SMASK_OUT;
    for (i = 0; i < SMASK_FEAT; ++i) blob.feat_std[i] = 1.0f;
    blob.head_b[0] = 0.0f;   /* the wall of the gate test above */
    blob.head_b[1] = 0.5f;
    blob.head_b[2] = 0.5f;
    blob.head_b[3] = 5.0f;
    for (i = 0; i < N; ++i)
        in[2 * i] = in[2 * i + 1] = (int16_t)lrint(6000.0 * sin(w * (double)i));

    make_scene_config(&cfg, 0);
    spa_stereo_upmix_config_set_scene_mask_blob(&cfg, &blob, sizeof(blob));
    assert(spa_stereo_upmix_init(&st, &cfg) == SPA_STEREO_UPMIX_OK);
    for (f = 0; f + BLOCK <= N; f += BLOCK)
        assert(spa_stereo_upmix_process_s16(&st, in + f * 2, BLOCK,
                                            out + f * TEST_CHANNELS, BLOCK) == SPA_STEREO_UPMIX_OK);
    assert(st._runtime._scene.gate_state == 0);           /* this song's wall shut it */

    assert(spa_stereo_upmix_scene_track_change(&st) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_process_s16(&st, in, BLOCK, out, BLOCK) == SPA_STEREO_UPMIX_OK);
    assert(st._runtime._scene.gate_state == 1);           /* the latch did not carry over */
    assert(st._runtime._scene.gate_g == 1.0f);            /* the move of the next song starts un-gated */
    /* (the EMAs are not checked here: the net carries on across a track change, so a
     * voc row inside this same call has already re-seeded them from the new song) */
    for (f = BLOCK; f + BLOCK <= N; f += BLOCK)
        assert(spa_stereo_upmix_process_s16(&st, in + f * 2, BLOCK,
                                            out + f * TEST_CHANNELS, BLOCK) == SPA_STEREO_UPMIX_OK);
    assert(st._runtime._scene.gate_state == 0);           /* re-seeded EMAs: it shuts again */

    assert(spa_stereo_upmix_reset(&st) == SPA_STEREO_UPMIX_OK);
    assert(st._runtime._scene.gate_state == 1 && st._runtime._scene.gate_g == 1.0f);
    assert(st._runtime._scene.e_dif == 0.0f && st._runtime._scene.e_sum == 0.0f);
    assert(st._runtime._scene.gate_cnt == 0 && st._runtime._scene.gate_seeded == 0);
}

/* The centre trim (round 9): when the linked guard stage binds on centre bus 2
 * (0.404 (L+R) + 0.718 C) - which a loud partly-moved centred voice does, since
 * the bus drive 0.808 (1-w) M + 0.718 sqrt(2 w (2-w)) M peaks at 1.30 M near
 * w = 0.4 - the reduction is fed back as a scale on centre_vocal's share.  The
 * voice then stays as phantom as the master forces, POWER-PRESERVINGLY: a
 * centred source keeps 2 M^2 at every w.  Pinned here against a /4 render of
 * the same sine (the engine is level invariant, the guard idle, scale exactly 1):
 * the loud render must end with clearly less voice on C, more on L+R, and the
 * same L+R+C power.  A quiet render must leave the scale at exactly 1. */
static void test_centre_trim_yields_the_move_when_bus2_binds(void)
{
    enum { N = 288000, BLOCK = 768, TAIL = 72000 };   /* 6 s, last 1.5 s judged */
    static struct spa_stereo_upmix st;
    static struct scene_mask_weights blob;
    static int16_t in[N * 2], out[N * TEST_CHANNELS];
    struct spa_stereo_upmix_config cfg;
    const double w = 2.0 * 3.14159265358979323846 * 1000.0 / 48000.0;
    double c_pow[2] = { 0.0, 0.0 }, lr_pow[2] = { 0.0, 0.0 }, tot_pow[2] = { 0.0, 0.0 };
    float cs_min = 1.0f, cs_end = 1.0f;
    int bind_bus2 = 0, held_b2 = 0;
    size_t i, f;
    int pass;

    memset(&blob, 0, sizeof(blob));
    memcpy(blob.magic, SMASK_MAGIC, sizeof(blob.magic));
    blob.ch = SMASK_CH; blob.hidden = SMASK_HID; blob.n_out = SMASK_OUT;
    for (i = 0; i < SMASK_FEAT; ++i) blob.feat_std[i] = 1.0f;
    blob.head_b[0] = 5.0f;   /* confident lead vocal, as in the bus-2 spillover test */

    for (pass = 0; pass < 2; ++pass) {
        const int amp = pass == 0 ? 30000 : 7500;   /* loud: bus 2 binds past the spill; /4: guard idle */

        for (i = 0; i < N; ++i)
            in[2 * i] = in[2 * i + 1] = (int16_t)lrint((double)amp * sin(w * (double)i));

        make_scene_config(&cfg, 0);
        spa_stereo_upmix_config_set_scene_mask_blob(&cfg, &blob, sizeof(blob));
        spa_stereo_upmix_config_set_scene_centre(&cfg, 0.50f);
        assert(spa_stereo_upmix_init(&st, &cfg) == SPA_STEREO_UPMIX_OK);
        assert(st._runtime._scene.centre_scale == 1.0f);   /* idle until the guard binds on bus 2 */

        for (f = 0; f < N; f += BLOCK) {
            assert(spa_stereo_upmix_process_s16(&st, in + f * 2, BLOCK,
                                                out + f * TEST_CHANNELS, BLOCK) == SPA_STEREO_UPMIX_OK);
            if (pass == 0) {
                if (st._runtime._scene.centre_scale < cs_min) cs_min = st._runtime._scene.centre_scale;
                if (st._runtime._guard_reduction[4] == 2.0f && st._runtime._guard_reduction[0] > 0.0f)
                    bind_bus2 = 1;
                if (st._runtime._guard_reduction[3] > 0.0f) held_b2 = 1;
            }
        }
        assert_cabin_buses_bounded(out, N);
        if (pass == 0) cs_end = st._runtime._scene.centre_scale;
        for (i = N - TAIL; i < N; ++i) {
            const double l = out[i * TEST_CHANNELS + 0], r = out[i * TEST_CHANNELS + 1];
            const double c = out[i * TEST_CHANNELS + 2];

            c_pow[pass] += c * c;
            lr_pow[pass] += l * l + r * r;
            tot_pow[pass] += l * l + r * r + c * c;
        }
        if (pass == 1) {
            assert(st._runtime._guard_reduction[0] == 0.0f && st._runtime._guard_reduction[3] == 0.0f);
            assert(st._runtime._centre_trim == 0.0f);
            assert(st._runtime._scene.centre_scale == 1.0f);   /* exactly 1, to the sample */
        }
    }
    assert(!bind_bus2 && !held_b2);                    /* cap avoids this bus-2 overload */
    assert(cs_min == 1.0f);                           /* no trim park at any block */
    assert(cs_end == 1.0f);                           /* full requested authority remains */
    /* Amplitude /4 = power /16.  Against a mere 4x scaling of the untrimmed
     * quiet render, the loud C holds clearly less of the voice (the move was
     * yielded and the spill shares it), L+R clearly more, and the centred
     * source's power is kept: the total matches within 20 % - the loud tail
     * still carries the spill's own residue from the park's events. */
    assert(c_pow[1] > 1e8 && fabs(c_pow[0]/(16.0*c_pow[1])-1.0) < 0.05);
    assert(lr_pow[1] > 1e8 && fabs(lr_pow[0]/(16.0*lr_pow[1])-1.0) < 0.05);
    assert(fabs(tot_pow[0]/(16.0*tot_pow[1])-1.0) < 0.05);
}

/* Asymmetric top ceilings matched to the car's speaker paths:
 * 1) SCENE_CENTRE_TOP_LO/HI (4-6 kHz) keeps >= 6 kHz centred vocals out of C
 *    (where R219 is 11-15 dB weaker than the front tweeters) and on L/R;
 * 2) tx_top (6-10 kHz) allows <= 6 kHz eligible instruments to move onto the
 *    forward-aimed R14/R16 rear-door tweeters, tapers at 8 kHz, and blocks
 *    front subtraction above 10 kHz on both NORMAL and INTENSE. */
static void test_top_ceilings_protect_centre_and_above_10k(void)
{
    enum { N = 96000, BLOCK = 768, TAIL = 48000 };   /* 125 * 768 = 96000 exact */
    static struct spa_stereo_upmix st;
    static struct scene_mask_weights blob;
    static int16_t in[N * 2], out[N * TEST_CHANNELS];
    struct spa_stereo_upmix_config cfg;
    size_t i, f;
    int lv;

    /* Part A: centred vocal at 1 kHz moves to C; at 7.5 kHz (> 6 kHz) stays on L/R */
    memset(&blob, 0, sizeof(blob));
    memcpy(blob.magic, SMASK_MAGIC, sizeof(blob.magic));
    blob.ch = SMASK_CH; blob.hidden = SMASK_HID; blob.n_out = SMASK_OUT;
    for (i = 0; i < SMASK_FEAT; ++i) blob.feat_std[i] = 1.0f;
    blob.head_b[0] = 6.0f;   /* confident lead vocal */

    for (lv = SPA_UPMIX_LEVEL_NORMAL; lv <= SPA_UPMIX_LEVEL_INTENSE; ++lv) {
        double c_1k = 0.0, lr_1k = 0.0, c_7k5 = 0.0, lr_7k5 = 0.0, in_7k5 = 0.0;
        const double w1 = 2.0 * 3.14159265358979323846 * 1000.0 / 48000.0;
        const double w7 = 2.0 * 3.14159265358979323846 * 7500.0 / 48000.0;

        make_scene_config(&cfg, 0);
        spa_stereo_upmix_config_set_vehicle_scene(&cfg);
        cfg.level = lv;
        spa_stereo_upmix_config_set_scene_mask_blob(&cfg, &blob, sizeof(blob));
        spa_stereo_upmix_config_set_scene_rear_floor_db(&cfg, 0.0f);

        for (i = 0; i < N; ++i)
            in[2 * i] = in[2 * i + 1] = (int16_t)lrint(6000.0 * sin(w1 * (double)i));
        assert(spa_stereo_upmix_init(&st, &cfg) == SPA_STEREO_UPMIX_OK);
        for (f = 0; f + BLOCK <= N; f += BLOCK)
            assert(spa_stereo_upmix_process_s16(&st, in + f * 2, BLOCK,
                                                out + f * TEST_CHANNELS, BLOCK) == SPA_STEREO_UPMIX_OK);
        for (i = TAIL; i < N; ++i) {
            const double l = out[i * TEST_CHANNELS + 0], r = out[i * TEST_CHANNELS + 1];
            const double c = out[i * TEST_CHANNELS + 2];
            lr_1k += l * l + r * r;
            c_1k += c * c;
        }
        assert(c_1k > 0.35 * (lr_1k + c_1k));              /* 1 kHz vocal extracted to C */

        for (i = 0; i < N; ++i)
            in[2 * i] = in[2 * i + 1] = (int16_t)lrint(6000.0 * sin(w7 * (double)i));
        assert(spa_stereo_upmix_init(&st, &cfg) == SPA_STEREO_UPMIX_OK);
        for (f = 0; f + BLOCK <= N; f += BLOCK)
            assert(spa_stereo_upmix_process_s16(&st, in + f * 2, BLOCK,
                                                out + f * TEST_CHANNELS, BLOCK) == SPA_STEREO_UPMIX_OK);
        for (i = TAIL; i < N; ++i) {
            const double l = out[i * TEST_CHANNELS + 0], r = out[i * TEST_CHANNELS + 1];
            const double c = out[i * TEST_CHANNELS + 2];
            const double xi = in[2 * (i - SPA_SCENE_LATENCY_FRAMES)];
            lr_7k5 += l * l + r * r;
            c_7k5 += c * c;
            in_7k5 += 2.0 * xi * xi;
        }
        assert(c_7k5 < 1e-4 * lr_7k5);                     /* > 6 kHz blocked from C */
        assert(lr_7k5 > 0.90 * in_7k5);                    /* kept on front L/R */
    }

    /* Part B: eligible left-only instrument at 5 kHz, 8 kHz, 12 kHz on top of a
     * centred 3 kHz bed, verifying tx_top (6-10 kHz) on both NORMAL and INTENSE. */
    for (lv = SPA_UPMIX_LEVEL_NORMAL; lv <= SPA_UPMIX_LEVEL_INTENSE; ++lv) {
        const double freqs[3] = { 5000.0, 8000.0, 12000.0 };
        const double w_bed = 2.0 * 3.14159265358979323846 * 3000.0 / 48000.0;
        float elig[257], prot[257];
        double keep_ratio[3];
        int k;

        for (i = 0; i < 257; ++i) {
            const int is_bed = (double)i * 48000.0 / 512.0 < 3800.0;
            elig[i] = is_bed ? 0.0f : 1.0f;
            prot[i] = is_bed ? 1.0f : 0.0f;
        }
        make_scene_config(&cfg, 0);
        spa_stereo_upmix_config_set_vehicle_scene(&cfg);
        cfg.level = lv;
        spa_stereo_upmix_config_set_scene_rear_floor_db(&cfg, 0.0f);

        for (k = 0; k < 3; ++k) {
            const double wk = 2.0 * 3.14159265358979323846 * freqs[k] / 48000.0;
            double l_re = 0.0, l_im = 0.0, in_re = 0.0, in_im = 0.0;

            for (i = 0; i < N; ++i) {
                const double bed = 8000.0 * sin(w_bed * (double)i);
                const double inst = 4000.0 * sin(wk * (double)i);
                in[2 * i]     = (int16_t)lrint(bed + inst);
                in[2 * i + 1] = (int16_t)lrint(bed);
            }
            assert(spa_stereo_upmix_init(&st, &cfg) == SPA_STEREO_UPMIX_OK);
            assert(spa_stereo_upmix_scene_set_mask(&st, elig, prot, 257) == SPA_STEREO_UPMIX_OK);
            for (f = 0; f + BLOCK <= N; f += BLOCK)
                assert(spa_stereo_upmix_process_s16(&st, in + f * 2, BLOCK,
                                                    out + f * TEST_CHANNELS, BLOCK) == SPA_STEREO_UPMIX_OK);
            for (i = TAIL; i < N; ++i) {
                const double c = cos(wk * (double)i), s = sin(wk * (double)i);
                const double l = out[i * TEST_CHANNELS + 0];
                const double xi = in[2 * (i - SPA_SCENE_LATENCY_FRAMES)];
                l_re += l * c; l_im += l * s;
                in_re += xi * c; in_im += xi * s;
            }
            keep_ratio[k] = (l_re * l_re + l_im * l_im) / (in_re * in_re + in_im * in_im);
        }
        /* Monotonic front retention: 5 kHz transfers most, 8 kHz tapers, 12 kHz unsubtracted */
        assert(keep_ratio[0] < 0.45);
        assert(keep_ratio[1] > keep_ratio[0] + 0.15 && keep_ratio[1] < 0.90);
        if (lv == SPA_UPMIX_LEVEL_INTENSE) {
            /* At 12 kHz the 7.2 kHz shelf retains 91.2% of input power. */
            assert(fabs(keep_ratio[2] - 0.912) < 0.015);
        } else {
            assert(keep_ratio[2] > 0.96 && keep_ratio[2] < 1.04);
        }
    }
}

/* Demodulate one exact-period tone over [start, end) into front (L,R,C) and rear (Ls,Rs) power. */
static void demod_tone_front_rear(const int16_t *out, size_t start, size_t end, double hz,
                                  double *front_p, double *rear_p)
{
    const double w = 2.0 * 3.14159265358979323846 * hz / 48000.0;
    const double inv = 2.0 / (double)(end - start);
    double re[5] = { 0.0, 0.0, 0.0, 0.0, 0.0 };
    double im[5] = { 0.0, 0.0, 0.0, 0.0, 0.0 };
    static const int ch_map[5] = { 0, 1, 2, 4, 5 };
    size_t i;
    int c;

    for (i = start; i < end; ++i) {
        const double cs = cos(w * (double)i), sn = sin(w * (double)i);
        const int16_t *o = out + i * TEST_CHANNELS;
        for (c = 0; c < 5; ++c) {
            const double v = (double)o[ch_map[c]];
            re[c] += v * cs;
            im[c] += v * sn;
        }
    }
    for (c = 0; c < 5; ++c) {
        re[c] *= inv;
        im[c] *= inv;
    }
    *front_p = re[0] * re[0] + im[0] * im[0] + re[1] * re[1] + im[1] * im[1] + re[2] * re[2] + im[2] * im[2];
    *rear_p  = re[3] * re[3] + im[3] * im[3] + re[4] * re[4] + im[4] * im[4];
}

/* Round 6: INTENSE place_commit commits off-centre parts past the +10 dB rear precedence threshold
 * under soft mask eligibility while reducing coherent centred leakage, holding steady frame-to-frame
 * rear share (no chattering), preserving place_commit across engine state resets, and leaving NORMAL
 * bit-exact to the sample. */
static void test_intense_place_commit_places_decisively_without_vocal_leak_or_chatter(void)
{
    enum { N = 168000, BLOCK = 768, SETTLE = 96000, WIN = 2400 };
    static struct scene_state bare;
    static struct spa_stereo_upmix st_a, st_b;
    static int16_t in[N * 2], out_a[N * TEST_CHANNELS], out_b[N * TEST_CHANNELS];
    struct scene_config scfg;
    struct spa_stereo_upmix_config cfg_a, cfg_b;
    float elig[257], prot[257];
    const double w_c1 = 2.0 * 3.14159265358979323846 * 760.0 / 48000.0;
    const double w_c2 = 2.0 * 3.14159265358979323846 * 2680.0 / 48000.0;
    const double w_p1 = 2.0 * 3.14159265358979323846 * 1360.0 / 48000.0;
    const double w_p2 = 2.0 * 3.14159265358979323846 * 2160.0 / 48000.0;
    const double g1_l = sqrt(0.875), g1_r = sqrt(0.125);   /* pan -0.75 */
    const double g2_l = sqrt(0.225), g2_r = sqrt(0.775);   /* pan +0.55 */
    double f0_c1, r0_c1, f1_c1, r1_c1, f0_c2, r0_c2, f1_c2, r1_c2;
    double f0_p1, r0_p1, f1_p1, r1_p1, f0_p2, r0_p2, f1_p2, r1_p2;
    size_t i, f;
    int k;

    /* 1. Bare engine defaults place_commit to 0 (matching Python reference) and preserves it across resets;
     * config setter clamps [0, 1] and init rejects out-of-range manual edits. */
    scene_config_defaults(&scfg);
    assert(scene_engine_init(&bare, &scfg) == 0);
    assert(bare.place_commit == 0.0f);
    bare.place_commit = 0.75f;
    scene_engine_reset_state(&bare);
    assert(bare.place_commit == 0.75f);

    spa_stereo_upmix_default_config(&cfg_a);
    assert(cfg_a.scene_place_commit == 1.0f);
    spa_stereo_upmix_config_set_scene_place_commit(&cfg_a, -0.25f);
    assert(cfg_a.scene_place_commit == 0.0f);
    spa_stereo_upmix_config_set_scene_place_commit(&cfg_a, 1.50f);
    assert(cfg_a.scene_place_commit == 1.0f);
    cfg_a.backend = SPA_STEREO_UPMIX_SCENE;
    cfg_a.scene_place_commit = 1.25f;
    assert(spa_stereo_upmix_init(&st_a, &cfg_a) == SPA_STEREO_UPMIX_ERROR_CONFIG);

    /* Multi-source mix: two centred vocal-band harmonics (760 Hz, 2680 Hz) + two panned instruments
     * (1360 Hz at -0.75, 2160 Hz at +0.55) under ambiguous soft eligibility (0.42). */
    for (i = 0; i < N; ++i) {
        const double c = 5500.0 * sin(w_c1 * (double)i) + 4800.0 * sin(w_c2 * (double)i);
        const double p1 = 4200.0 * sin(w_p1 * (double)i);
        const double p2 = 4200.0 * sin(w_p2 * (double)i);
        in[2 * i]     = (int16_t)lrint(c + g1_l * p1 + g2_l * p2);
        in[2 * i + 1] = (int16_t)lrint(c + g1_r * p1 + g2_r * p2);
    }
    for (i = 0; i < 257; ++i) {
        elig[i] = 0.42f;
        prot[i] = 0.15f;
    }

    /* 2. NORMAL ignores scene_place_commit to the exact PCM sample. */
    make_scene_config(&cfg_a, 0);
    spa_stereo_upmix_config_set_vehicle_scene(&cfg_a);
    spa_stereo_upmix_config_set_scene_rear_floor_db(&cfg_a, 0.0f);
    cfg_a.level = SPA_UPMIX_LEVEL_NORMAL;
    cfg_b = cfg_a;
    spa_stereo_upmix_config_set_scene_place_commit(&cfg_a, 0.0f);
    spa_stereo_upmix_config_set_scene_place_commit(&cfg_b, 1.0f);
    assert(spa_stereo_upmix_init(&st_a, &cfg_a) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_init(&st_b, &cfg_b) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_scene_set_mask(&st_a, elig, prot, 257) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_scene_set_mask(&st_b, elig, prot, 257) == SPA_STEREO_UPMIX_OK);
    for (f = 0; f + BLOCK <= N; f += BLOCK) {
        assert(spa_stereo_upmix_process_s16(&st_a, in + f * 2, BLOCK, out_a + f * TEST_CHANNELS, BLOCK) == SPA_STEREO_UPMIX_OK);
        assert(spa_stereo_upmix_process_s16(&st_b, in + f * 2, BLOCK, out_b + f * TEST_CHANNELS, BLOCK) == SPA_STEREO_UPMIX_OK);
    }
    assert(memcmp(out_a, out_b, (N / BLOCK) * BLOCK * TEST_CHANNELS * sizeof(int16_t)) == 0);

    /* 3. INTENSE with place_commit = 1 vs 0: panned parts cross +10 dB rear-over-front, centred
     * harmonics drop in rear share, and 50 ms frame-to-frame rear-share variance stays near zero. */
    cfg_a.level = SPA_UPMIX_LEVEL_INTENSE;
    cfg_b.level = SPA_UPMIX_LEVEL_INTENSE;
    assert(spa_stereo_upmix_init(&st_a, &cfg_a) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_init(&st_b, &cfg_b) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_scene_set_mask(&st_a, elig, prot, 257) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_scene_set_mask(&st_b, elig, prot, 257) == SPA_STEREO_UPMIX_OK);
    for (f = 0; f + BLOCK <= N; f += BLOCK) {
        assert(spa_stereo_upmix_process_s16(&st_a, in + f * 2, BLOCK, out_a + f * TEST_CHANNELS, BLOCK) == SPA_STEREO_UPMIX_OK);
        assert(spa_stereo_upmix_process_s16(&st_b, in + f * 2, BLOCK, out_b + f * TEST_CHANNELS, BLOCK) == SPA_STEREO_UPMIX_OK);
    }

    {
        const size_t end = (N / BLOCK) * BLOCK;
        const size_t n_win = (end - SETTLE) / WIN;
        const size_t settle_end = SETTLE + n_win * WIN;
        double sh0_c1, sh1_c1, sh0_c2, sh1_c2;

        demod_tone_front_rear(out_a, SETTLE, settle_end, 760.0,  &f0_c1, &r0_c1);
        demod_tone_front_rear(out_b, SETTLE, settle_end, 760.0,  &f1_c1, &r1_c1);
        demod_tone_front_rear(out_a, SETTLE, settle_end, 2680.0, &f0_c2, &r0_c2);
        demod_tone_front_rear(out_b, SETTLE, settle_end, 2680.0, &f1_c2, &r1_c2);
        demod_tone_front_rear(out_a, SETTLE, settle_end, 1360.0, &f0_p1, &r0_p1);
        demod_tone_front_rear(out_b, SETTLE, settle_end, 1360.0, &f1_p1, &r1_p1);
        demod_tone_front_rear(out_a, SETTLE, settle_end, 2160.0, &f0_p2, &r0_p2);
        demod_tone_front_rear(out_b, SETTLE, settle_end, 2160.0, &f1_p2, &r1_p2);

        /* Panned parts: rear/front power ratio rises markedly and exceeds +10 dB (> 10x). */
        assert(r1_p1 / (f1_p1 + 1.0) > 2.5 * (r0_p1 / (f0_p1 + 1.0)));
        assert(r1_p2 / (f1_p2 + 1.0) > 2.5 * (r0_p2 / (f0_p2 + 1.0)));
        assert(r1_p1 / (f1_p1 + 1.0) > 10.0);
        assert(r1_p2 / (f1_p2 + 1.0) > 10.0);

        /* Centred parts: rear share does not rise (coherent-centre taper cuts soft-mask leakage). */
        sh0_c1 = r0_c1 / (f0_c1 + r0_c1 + 1.0);
        sh1_c1 = r1_c1 / (f1_c1 + r1_c1 + 1.0);
        sh0_c2 = r0_c2 / (f0_c2 + r0_c2 + 1.0);
        sh1_c2 = r1_c2 / (f1_c2 + r1_c2 + 1.0);
        assert(sh1_c1 < sh0_c1);
        assert(sh1_c2 < sh0_c2);

        /* 50 ms frame-to-frame rear-share variance on both panned parts stays tiny (no chattering). */
        for (k = 0; k < 2; ++k) {
            const double hz = k == 0 ? 1360.0 : 2160.0;
            double mean = 0.0, m2 = 0.0;
            size_t w_idx;
            for (w_idx = 0; w_idx < n_win; ++w_idx) {
                double fp, rp, sh, delta;
                demod_tone_front_rear(out_b, SETTLE + w_idx * WIN, SETTLE + (w_idx + 1u) * WIN, hz, &fp, &rp);
                sh = rp / (fp + rp + 1.0);
                delta = sh - mean;
                mean += delta / (double)(w_idx + 1u);
                m2 += delta * (sh - mean);
            }
            assert(m2 / (double)n_win < 1.0e-3);
        }
    }
}

/* Round 10 review regressions:
 * 1) set_level() followed by reset() must land directly on the requested level
 *    and clear caller-owned scene scales (tx_scale, centre_scale);
 * 2) waking from settled SPA_UPMIX_LEVEL_OFF must clear held trims/timers,
 *    guard reductions, LFE polarity/biquads, cadence counter, and stale tuning;
 * 3) non-finite frame_gain (NaN, +-Inf, overflow-range float) must never escape
 *    into F32 PCM6, invoke undefined float->int conversion, or pin held[0];
 * 4) scene_clear_mask() must immediately clear centre_on and voc_band. */
static void test_reset_off_wake_and_nonfinite_gain(void)
{
    enum { N = 96000, BLOCK = 768 };
    static struct spa_stereo_upmix st;
    static struct scene_mask_weights blob;
    static int16_t in[N * 2], out[N * TEST_CHANNELS];
    static float in_f32[BLOCK * 2], out_f32[BLOCK * TEST_CHANNELS];
    float gains_hot[BLOCK], gains_bad[BLOCK];
    struct spa_stereo_upmix_config cfg;
    const double w_voc = 2.0 * 3.14159265358979323846 * 520.0 / 48000.0;
    const double w_side = 2.0 * 3.14159265358979323846 * 1480.0 / 48000.0;
    const double w_sub = 2.0 * 3.14159265358979323846 * 45.0 / 48000.0;
    size_t i, f;

    memset(&blob, 0, sizeof(blob));
    memcpy(blob.magic, SMASK_MAGIC, sizeof(blob.magic));
    blob.ch = SMASK_CH; blob.hidden = SMASK_HID; blob.n_out = SMASK_OUT;
    for (i = 0; i < SMASK_FEAT; ++i) blob.feat_std[i] = 1.0f;
    blob.head_b[0] = 6.0f;   /* confident vocal */

    for (i = 0; i < BLOCK; ++i) gains_hot[i] = 2.2f;
    for (i = 0; i < N; ++i) {
        if (i < N / 2u) {
            const int16_t v = (int16_t)lrint(17000.0 * sin(w_voc * (double)i));
            in[2 * i + 0] = v;
            in[2 * i + 1] = v;
        } else {
            const double side = 16000.0 * sin(w_side * (double)i);
            const double sub = 9000.0 * sin(w_sub * (double)i);
            in[2 * i + 0] = (int16_t)lrint(side + sub);
            in[2 * i + 1] = (int16_t)lrint(-side - sub);   /* anti-phase 45 Hz sub + wide side */
        }
    }

    make_scene_config(&cfg, 1);
    spa_stereo_upmix_config_set_vehicle_scene(&cfg);
    spa_stereo_upmix_config_set_scene_mask_blob(&cfg, &blob, sizeof(blob));
    spa_stereo_upmix_config_set_scene_centre(&cfg, 0.50f);
    assert(spa_stereo_upmix_init(&st, &cfg) == SPA_STEREO_UPMIX_OK);

    /* 1a. set_level(OFF) + reset() without an intermediate process call starts dry at OFF. */
    spa_stereo_upmix_set_level(&st, SPA_UPMIX_LEVEL_OFF);
    assert(spa_stereo_upmix_reset(&st) == SPA_STEREO_UPMIX_OK);
    assert(st._level_applied == SPA_UPMIX_LEVEL_OFF);
    assert(st._wet == 0.0f);
    assert(spa_stereo_upmix_process_s16(&st, in, BLOCK, out, BLOCK) == SPA_STEREO_UPMIX_OK);
    for (i = 0; i < BLOCK; ++i) {
        assert(out[i * TEST_CHANNELS + SPA_STEREO_UPMIX_CHANNEL_C] == 0);
        assert(out[i * TEST_CHANNELS + SPA_STEREO_UPMIX_CHANNEL_LFE] == 0);
        assert(out[i * TEST_CHANNELS + SPA_STEREO_UPMIX_CHANNEL_LS] == 0);
        assert(out[i * TEST_CHANNELS + SPA_STEREO_UPMIX_CHANNEL_RS] == 0);
    }

    /* 1b. OFF -> set_level(INTENSE) + reset() lands directly on INTENSE without fade. */
    spa_stereo_upmix_set_level(&st, SPA_UPMIX_LEVEL_INTENSE);
    assert(spa_stereo_upmix_reset(&st) == SPA_STEREO_UPMIX_OK);
    assert(st._level_applied == SPA_UPMIX_LEVEL_INTENSE);
    assert(st._wet == 1.0f);
    assert(fabsf(st._runtime._scene.place_commit - cfg.scene_place_commit) < 1.0e-6f);
    assert(fabsf(st._runtime._scene.front_side_keep - cfg.scene_front_side_keep) < 1.0e-6f);

    /* Drive loud INTENSE stream so _centre_trim, _tx_trim, guard held[], and anti-phase LFE engage. */
    for (f = 0; f < N; f += BLOCK)
        assert(spa_stereo_upmix_process_gain_s16(&st, in + f * 2, BLOCK,
                                                 out + f * TEST_CHANNELS, BLOCK, gains_hot) == SPA_STEREO_UPMIX_OK);
    /* Reset/wake coverage needs a dirty centre state even when the new
     * gain law does not create the legacy coherent overload. */
    printf("cap reset fixture: measured centre trim %.9g before injection\n", st._runtime._centre_trim);
    st._runtime._centre_trim = 1.0f;
    st._runtime._centre_quiet = 0.0f;
    st._runtime._scene.centre_scale = 0.0f;
    assert(st._runtime._centre_trim > 0.9f);
    assert(st._runtime._tx_trim > 0.05f);
    assert(st._runtime._lfe_polarity < 0.0f);
    assert(st._runtime._scene.centre_on == 1);
    assert(st._runtime._scene.voc_band > 0.1f);

    /* 4. Clearing the mask via scene_set_mask(NULL, NULL, 0) immediately clears centre_on and voc_band. */
    assert(spa_stereo_upmix_scene_set_mask(&st, NULL, NULL, 0) == SPA_STEREO_UPMIX_OK);
    assert(st._runtime._scene.centre_on == 0);
    assert(st._runtime._scene.voc_band == 0.0f);

    /* Re-engage loud trims, then fade into settled SPA_UPMIX_LEVEL_OFF (_wet == 0). */
    for (f = N / 2u; f < N / 2u + 24u * BLOCK; f += BLOCK)
        assert(spa_stereo_upmix_process_gain_s16(&st, in + f * 2, BLOCK,
                                                 out + f * TEST_CHANNELS, BLOCK, gains_hot) == SPA_STEREO_UPMIX_OK);
    /* Reset/wake coverage needs a dirty centre state even when the new
     * gain law does not create the legacy coherent overload. */
    printf("cap reset fixture: measured centre trim %.9g before injection\n", st._runtime._centre_trim);
    st._runtime._centre_trim = 1.0f;
    st._runtime._centre_quiet = 0.0f;
    st._runtime._scene.centre_scale = 0.0f;
    assert(st._runtime._centre_trim > 0.9f);
    assert(st._runtime._tx_trim > 0.05f);
    spa_stereo_upmix_set_level(&st, SPA_UPMIX_LEVEL_OFF);
    for (f = N / 2u; f < N / 2u + 32u * BLOCK; f += BLOCK)
        assert(spa_stereo_upmix_process_gain_s16(&st, in + f * 2, BLOCK,
                                                 out + f * TEST_CHANNELS, BLOCK, gains_hot) == SPA_STEREO_UPMIX_OK);
    assert(st._wet == 0.0f);

    /* 2. While settled in OFF, 2 blocks of quiet in-phase music pass through _dry_ring,
     * then wake to NORMAL: no stale trims, polarity, guard reductions, cadence, or INTENSE tune. */
    for (i = 0; i < BLOCK * 2; ++i) in[i] = (int16_t)(in[i] / 8);
    for (f = 0; f < 2u * BLOCK; f += BLOCK)
        assert(spa_stereo_upmix_process_s16(&st, in, BLOCK, out, BLOCK) == SPA_STEREO_UPMIX_OK);
    assert(st._wet == 0.0f);
    spa_stereo_upmix_set_level(&st, SPA_UPMIX_LEVEL_NORMAL);
    assert(spa_stereo_upmix_process_s16(&st, in, BLOCK, out, BLOCK) == SPA_STEREO_UPMIX_OK);
    assert(st._runtime._centre_trim == 0.0f);
    assert(fabsf(st._runtime._centre_quiet - (float)BLOCK / 48000.0f) < 1.0e-6f);
    assert(st._runtime._scene.centre_scale == 1.0f);
    assert(st._runtime._tx_trim == 0.0f);
    assert(st._runtime._scene.tx_scale == 1.0f);
    assert(st._runtime._guard_reduction[0] == 0.0f && st._runtime._guard_reduction[1] == 0.0f);
    assert(st._runtime._guard_reduction[2] == 0.0f && st._runtime._guard_reduction[3] == 0.0f);
    assert(st._runtime._lfe_polarity > 0.99f);
    assert(st._runtime._scene_pushed == (uint64_t)BLOCK);
    assert(st._runtime._scene.place_commit == 0.0f);
    assert(st._runtime._scene.front_side_keep == 0.0f);

    /* Also verify reset() directly restores caller-owned scene scales before any process() call. */
    st._runtime._scene.tx_scale = 0.42f;
    st._runtime._scene.centre_scale = 0.0f;
    assert(spa_stereo_upmix_reset(&st) == SPA_STEREO_UPMIX_OK);
    assert(st._runtime._scene.tx_scale == 1.0f);
    assert(st._runtime._scene.centre_scale == 1.0f);

    /* 3. Non-finite frame_gain (NaN, +Inf, -Inf, overflow-range float) never leaks NaN/Inf or pins guard. */
    for (i = 0; i < BLOCK; ++i) {
        in_f32[2 * i + 0] = 0.25f * sinf(0.1f * (float)i);
        in_f32[2 * i + 1] = -0.25f * cosf(0.1f * (float)i);
        gains_bad[i] = (i & 3u) == 0u ? (float)NAN
                     : (i & 3u) == 1u ? (float)INFINITY
                     : (i & 3u) == 2u ? -(float)INFINITY : 1.0e38f;
    }
    assert(spa_stereo_upmix_process_gain_f32(&st, in_f32, BLOCK, out_f32, BLOCK, gains_bad) == SPA_STEREO_UPMIX_OK);
    for (i = 0; i < BLOCK * TEST_CHANNELS; ++i) {
        assert(isfinite(out_f32[i]));
        assert(out_f32[i] == 0.0f);
    }
    assert(st._runtime._guard_reduction[0] == 0.0f);
    assert(spa_stereo_upmix_process_gain_s16(&st, in, BLOCK, out, BLOCK, gains_bad) == SPA_STEREO_UPMIX_OK);
    assert(st._runtime._guard_reduction[0] == 0.0f);
}

/* An added look-ahead delays programme-gain automation with PCM. Compare
 * actual samples against the zero-look-ahead rail under changing gains. */
static void test_scene_lookahead_programme_gain(void)
{
    enum { N = 16384, BLOCK = 512, D = 3 * SMASK_HOP };
    static struct spa_stereo_upmix a, b;
    static float in[N * 2], gain[N], oa[N * 6], ob[N * 6];
    struct spa_stereo_upmix_config cfg;
    size_t i;
    spa_stereo_upmix_default_config(&cfg);
    cfg.backend = SPA_STEREO_UPMIX_SCENE;
    cfg.level = SPA_UPMIX_LEVEL_OFF;
    spa_stereo_upmix_config_set_lfe(&cfg, 0);
    assert(spa_stereo_upmix_init(&a, &cfg) == SPA_STEREO_UPMIX_OK);
    spa_stereo_upmix_config_set_scene_lookahead(&cfg, 3);
    assert(spa_stereo_upmix_init(&b, &cfg) == SPA_STEREO_UPMIX_OK);
    for (i = 0; i < N; i++) {
        in[2*i] = .1f * sinf((float)i * .037f);
        in[2*i+1] = -.7f * in[2*i];
        gain[i] = .5f + .25f * sinf((float)i * .003f);
    }
    for (i = 0; i < N; i += BLOCK) {
        assert(spa_stereo_upmix_process_gain_f32(&a, in+2*i, BLOCK, oa+6*i, BLOCK, gain+i) == SPA_STEREO_UPMIX_OK);
        assert(spa_stereo_upmix_process_gain_f32(&b, in+2*i, BLOCK, ob+6*i, BLOCK, gain+i) == SPA_STEREO_UPMIX_OK);
    }
    assert(!memcmp(ob+6*D, oa, (N-D)*6*sizeof(float)));
}

/* Model one off-centre source, a 36 s break, then a return at the same pan.
 * The descriptor sees only eligible group powers, as in the production path. */
static int admission_on_return(float transpose, int sustained, float memory_boost)
{
    struct scene_clusters clusters;
    struct scene_config cfg;
    const float hop_s = (float)SCENE_HOP / SCENE_SR;
    const float pan[2] = {-1.0f, -1.0f};
    const int ok[2] = {1, 1};
    float octaves[2] = {-0.5f, 0.5f};
    scene_config_defaults(&cfg);
    cfg.memory_boost = memory_boost;
    scene_clusters_init(&clusters, &cfg, hop_s);
    for (int f = 0; f < 9000; f++) {
        const int returning = f >= 8250;
        float power = expf(-0.06f * (float)(f % 60));
        if (f >= 1500 && !returning) power = 0.0f;
        if (f == 8250) {
            assert(clusters.n == 0 && clusters.n_memory == 1);
            octaves[0] += transpose;
            octaves[1] += transpose;
        }
        if (returning) power = sustained ? 0.2f : 0.3f * power;
        const float parts[2] = {power, 0.25f * power};
        scene_clusters_update_profile(&clusters, pan, parts, ok, 2, octaves);
        if (returning && clusters.n && clusters.c[0].admitted) {
            scene_clusters_reset(&clusters);
            assert(clusters.n_memory == 0);
            return f - 8250;
        }
    }
    assert(0 && "source failed to enter the stage");
    return -1;
}

static void test_sound_memory(void)
{
    const int cold = admission_on_return(0.0f, 0, 0.0f);
    const int repeat = admission_on_return(0.0f, 0, 0.75f);
    assert(repeat < cold);
    assert(admission_on_return(0.3f, 0, 0.75f) == repeat);
    assert(admission_on_return(2.0f, 0, 0.75f) == cold);
    assert(admission_on_return(0.0f, 1, 0.75f) == cold);
}

static void test_upmix_profiles_stock_51_and_clear_512(void)
{
    enum { N = 48000, BLOCK = 768, CH8 = SPA_STEREO_UPMIX_MAX_OUTPUT_CHANNELS };
    static struct spa_stereo_upmix st_a, st_b;
    static struct scene_mask_weights zero_blob;
    static int16_t in_s16[N * 2];
    static int16_t out6_a[N * TEST_CHANNELS], out6_b[N * TEST_CHANNELS];
    static float in_f32[N * 2], gain_hot[BLOCK];
    static float out8_a[N * CH8], out8_b[N * CH8];
    static int32_t out8_s32[BLOCK * CH8];
    static int16_t out8_s16[BLOCK * CH8];
    struct spa_stereo_upmix_config cfg_a, cfg_b;
    uint32_t rng = UINT32_C(0x5120BEEF);
    size_t i, f;

    assert(strcmp(spa_upmix_profile_name(SPA_UPMIX_PROFILE_STOCK_51), "stock_51") == 0);
    assert(strcmp(spa_upmix_profile_name(SPA_UPMIX_PROFILE_CLEAR_512), "clear_512") == 0);

    /* 1. stock_51 must be 100% bit-exact with the default vehicle scene config. */
    for (i = 0; i < N * 2; ++i) {
        rng = rng * UINT32_C(1664525) + UINT32_C(1013904223);
        in_s16[i] = (int16_t)(((int32_t)(rng >> 16) - 32768) / 3);
    }
    spa_stereo_upmix_default_config(&cfg_a);
    cfg_a.backend = SPA_STEREO_UPMIX_SCENE;
    spa_stereo_upmix_config_set_vehicle_scene(&cfg_a);
    spa_stereo_upmix_config_set_lfe(&cfg_a, 1);
    cfg_b = cfg_a;
    spa_stereo_upmix_config_set_profile(&cfg_b, SPA_UPMIX_PROFILE_STOCK_51);
    spa_stereo_upmix_config_set_output_channels(&cfg_b, 6u);
    assert(spa_stereo_upmix_init(&st_a, &cfg_a) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_init(&st_b, &cfg_b) == SPA_STEREO_UPMIX_OK);
    assert(st_b._runtime._scene.centre_clean_matrix == 0);
    assert(st_b._runtime._scene.height_gain == 0.0f);
    for (f = 0; f < N; f += BLOCK) {
        size_t n = N - f < BLOCK ? N - f : BLOCK;
        if (f == N / 2) {
            spa_stereo_upmix_set_level(&st_a, SPA_UPMIX_LEVEL_INTENSE);
            spa_stereo_upmix_set_level(&st_b, SPA_UPMIX_LEVEL_INTENSE);
        }
        assert(spa_stereo_upmix_process_s16(&st_a, in_s16 + f * 2, n,
                                            out6_a + f * TEST_CHANNELS, n) == SPA_STEREO_UPMIX_OK);
        assert(spa_stereo_upmix_process_s16(&st_b, in_s16 + f * 2, n,
                                            out6_b + f * TEST_CHANNELS, n) == SPA_STEREO_UPMIX_OK);
    }
    assert(memcmp(out6_a, out6_b, sizeof(out6_a)) == 0);

    /* 2. clear_512 profile defaults + soft Normal rear floor (-14 dB Normal -> -10 dB Intense). */
    memset(&zero_blob, 0, sizeof(zero_blob));
    memcpy(zero_blob.magic, SMASK_MAGIC, sizeof(zero_blob.magic));
    zero_blob.ch = SMASK_CH; zero_blob.hidden = SMASK_HID; zero_blob.n_out = SMASK_OUT;
    for (i = 0; i < SMASK_FEAT; ++i) zero_blob.feat_std[i] = 1.0f;
    for (i = 0; i < N; ++i)
        in_s16[2 * i] = in_s16[2 * i + 1] =
            (int16_t)(4000.0 * sin(2.0 * 3.14159265358979 * 440.0 * (double)i / 48000.0));

    spa_stereo_upmix_default_config(&cfg_a);
    cfg_a.backend = SPA_STEREO_UPMIX_SCENE;
    spa_stereo_upmix_config_set_vehicle_scene(&cfg_a);
    spa_stereo_upmix_config_set_scene_mask_blob(&cfg_a, &zero_blob, sizeof(zero_blob));
    cfg_a.level = SPA_UPMIX_LEVEL_NORMAL;
    cfg_b = cfg_a;
    spa_stereo_upmix_config_set_profile(&cfg_b, SPA_UPMIX_PROFILE_CLEAR_512);
    assert(cfg_b.profile == SPA_UPMIX_PROFILE_CLEAR_512);
    assert(cfg_b.scene.bleed_cancel == 0.0f);
    assert(spa_stereo_upmix_init(&st_a, &cfg_a) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_init(&st_b, &cfg_b) == SPA_STEREO_UPMIX_OK);
    assert(st_b._runtime._scene.centre_clean_matrix == 1);
    assert(st_b._runtime._scene.height_gain == 0.0f); /* 6ch clear_512 keeps height off */
    for (f = 0; f < N; f += BLOCK) {
        size_t n = N - f < BLOCK ? N - f : BLOCK;
        assert(spa_stereo_upmix_process_s16(&st_a, in_s16 + f * 2, n,
                                            out6_a + f * TEST_CHANNELS, n) == SPA_STEREO_UPMIX_OK);
        assert(spa_stereo_upmix_process_s16(&st_b, in_s16 + f * 2, n,
                                            out6_b + f * TEST_CHANNELS, n) == SPA_STEREO_UPMIX_OK);
    }
    assert(st_a._runtime._floor_gain == 0.0f);
    assert(st_b._runtime._floor_gain > 0.05f);
    {
        double f_b = 0.0, r_a = 0.0, r_b = 0.0, gap_b;
        for (i = N / 2; i < N; ++i) {
            const int16_t *oa = out6_a + i * TEST_CHANNELS;
            const int16_t *ob = out6_b + i * TEST_CHANNELS;
            f_b += (double)ob[0] * ob[0] + (double)ob[1] * ob[1] + (double)ob[2] * ob[2];
            r_a += (double)oa[4] * oa[4] + (double)oa[5] * oa[5];
            r_b += (double)ob[4] * ob[4] + (double)ob[5] * ob[5];
        }
        gap_b = 10.0 * log10(f_b / (r_b + 1.0));
        assert(r_b > r_a * 4.0);
        assert(gap_b > 12.5 && gap_b < 15.5); /* -14 dB soft Normal floor */
    }

    /* 2b. Diagonal cabin_guard (kInputMatrixClear vs kInputMatrix): with bleed_cancel=0 and
     *     rear_floor=0 on both profiles, hot wide stereo causes stock_51's 0.475*L + 1.339*Ls
     *     bus collision to duck the rear substantially harder than clear_512's clean 1.339*Ls. */
    rng = UINT32_C(0xD1A65120);
    for (i = 0; i < N * 2; ++i) {
        rng = rng * UINT32_C(1664525) + UINT32_C(1013904223);
        in_f32[i] = ((float)((int32_t)(rng >> 16) - 32768)) * (0.60f / 32768.0f);
    }
    spa_stereo_upmix_default_config(&cfg_a);
    cfg_a.backend = SPA_STEREO_UPMIX_SCENE;
    spa_stereo_upmix_config_set_vehicle_scene(&cfg_a);
    spa_stereo_upmix_config_set_scene_bleed_cancel(&cfg_a, 0.0f);
    spa_stereo_upmix_config_set_scene_rear_floor_db(&cfg_a, 0.0f);
    cfg_a.level = SPA_UPMIX_LEVEL_INTENSE;
    cfg_b = cfg_a;
    spa_stereo_upmix_config_set_profile(&cfg_b, SPA_UPMIX_PROFILE_CLEAR_512);
    assert(spa_stereo_upmix_init(&st_a, &cfg_a) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_init(&st_b, &cfg_b) == SPA_STEREO_UPMIX_OK);
    {
        double sum_guard_stock = 0.0, sum_guard_clear = 0.0;
        for (f = 0; f < N; f += BLOCK) {
            size_t n = N - f < BLOCK ? N - f : BLOCK;
            assert(spa_stereo_upmix_process_gain_f32(&st_a, in_f32 + f * 2, n,
                                                     out8_a, n, NULL) == SPA_STEREO_UPMIX_OK);
            assert(spa_stereo_upmix_process_gain_f32(&st_b, in_f32 + f * 2, n,
                                                     out8_b, n, NULL) == SPA_STEREO_UPMIX_OK);
            sum_guard_stock += st_a._runtime._guard_reduction[0] + st_a._runtime._guard_reduction[1];
            sum_guard_clear += st_b._runtime._guard_reduction[0] + st_b._runtime._guard_reduction[1];
        }
        assert(sum_guard_stock > 0.5);
        assert(sum_guard_clear < sum_guard_stock * 0.5);
    }

    /* 3. clear_512 native 8ch 5.1.2 height synthesis: NORMAL/INTENSE glide, decorrelation,
     *    <500 Hz HP rejection, 0.48 FS height rail ceiling, F32/S32/S16, and OFF bypass. */
    rng = UINT32_C(0xCAFE5128);
    for (i = 0; i < N; ++i) {
        double t = (double)i / 48000.0;
        uint32_t r1, r2;
        float n1, n2;
        rng = rng * UINT32_C(1664525) + UINT32_C(1013904223); r1 = rng;
        rng = rng * UINT32_C(1664525) + UINT32_C(1013904223); r2 = rng;
        n1 = ((float)((int32_t)(r1 >> 16) - 32768)) * (0.25f / 32768.0f);
        n2 = ((float)((int32_t)(r2 >> 16) - 32768)) * (0.25f / 32768.0f);
        in_f32[2 * i + 0] = n1 + 0.15f * sinf((float)(2.0 * 3.14159265 * 2200.0 * t));
        in_f32[2 * i + 1] = n2 + 0.15f * cosf((float)(2.0 * 3.14159265 * 3700.0 * t));
    }
    spa_stereo_upmix_default_config(&cfg_b);
    cfg_b.backend = SPA_STEREO_UPMIX_SCENE;
    spa_stereo_upmix_config_set_vehicle_scene(&cfg_b);
    spa_stereo_upmix_config_set_lfe(&cfg_b, 1);
    spa_stereo_upmix_config_set_profile(&cfg_b, SPA_UPMIX_PROFILE_CLEAR_512);
    spa_stereo_upmix_config_set_output_channels(&cfg_b, 8u);
    cfg_b.level = SPA_UPMIX_LEVEL_NORMAL;
    assert(spa_stereo_upmix_init(&st_b, &cfg_b) == SPA_STEREO_UPMIX_OK);
    assert(fabsf(st_b._runtime._scene.height_gain - 0.65f) < 1e-6f);
    for (f = 0; f < N; f += BLOCK) {
        size_t n = N - f < BLOCK ? N - f : BLOCK;
        assert(spa_stereo_upmix_process_gain_f32(&st_b, in_f32 + f * 2, n,
                                                 out8_a + f * CH8, n, NULL) == SPA_STEREO_UPMIX_OK);
    }
    {
        double e_hl = 0.0, e_hr = 0.0, cross = 0.0, rms_norm;
        for (i = N / 2; i < N; ++i) {
            double hl = out8_a[i * CH8 + SPA_STEREO_UPMIX_CHANNEL_TFL];
            double hr = out8_a[i * CH8 + SPA_STEREO_UPMIX_CHANNEL_TFR];
            assert(isfinite(hl) && isfinite(hr));
            e_hl += hl * hl;
            e_hr += hr * hr;
            cross += hl * hr;
        }
        rms_norm = sqrt(0.5 * (e_hl + e_hr) / (double)(N / 2));
        assert(rms_norm > 0.01);
        assert(fabs(cross) / (sqrt(e_hl * e_hr) + 1e-12) < 0.35);

        /* Switch to INTENSE: height_gain glides 0.65 -> 0.85 and TFL/TFR RMS increases. */
        spa_stereo_upmix_set_level(&st_b, SPA_UPMIX_LEVEL_INTENSE);
        for (f = 0; f < N; f += BLOCK) {
            size_t n = N - f < BLOCK ? N - f : BLOCK;
            assert(spa_stereo_upmix_process_gain_f32(&st_b, in_f32 + f * 2, n,
                                                     out8_b + f * CH8, n, NULL) == SPA_STEREO_UPMIX_OK);
        }
        assert(fabsf(st_b._runtime._scene.height_gain - 0.85f) < 1e-5f);
        {
            double e_hi = 0.0, rms_int;
            for (i = N / 2; i < N; ++i) {
                double hl = out8_b[i * CH8 + SPA_STEREO_UPMIX_CHANNEL_TFL];
                double hr = out8_b[i * CH8 + SPA_STEREO_UPMIX_CHANNEL_TFR];
                e_hi += hl * hl + hr * hr;
            }
            rms_int = sqrt(0.5 * e_hi / (double)(N / 2));
            assert(rms_int > 1.25 * rms_norm);
        }
    }

    /* S32 and S16 8-channel APIs also emit non-zero height on clear_512. */
    for (i = 0; i < BLOCK * 2; ++i)
        in_s16[i] = (int16_t)(in_f32[i] * 24000.0f);
    assert(spa_stereo_upmix_process_s16_to_s32(&st_b, in_s16, BLOCK, out8_s32, BLOCK) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_process_s16(&st_b, in_s16, BLOCK, out8_s16, BLOCK) == SPA_STEREO_UPMIX_OK);
    {
        int nz32 = 0, nz16 = 0;
        for (i = 0; i < BLOCK; ++i) {
            if (out8_s32[i * CH8 + 6] || out8_s32[i * CH8 + 7]) nz32 = 1;
            if (out8_s16[i * CH8 + 6] || out8_s16[i * CH8 + 7]) nz16 = 1;
        }
        assert(nz32 && nz16);
    }

    /* 4. Height rail ceiling (0.29 FS = -10.75 dBFS) under hot 0 dBFS + +12 dB SoundCheck gain. */
    for (i = 0; i < BLOCK; ++i) gain_hot[i] = 4.0f;
    for (f = 0; f < N; f += BLOCK) {
        size_t n = N - f < BLOCK ? N - f : BLOCK;
        assert(spa_stereo_upmix_process_gain_f32(&st_b, in_f32 + f * 2, n,
                                                 out8_a + f * CH8, n, gain_hot) == SPA_STEREO_UPMIX_OK);
    }
    assert(st_b._runtime._guard_reduction[5] > 0.0f);
    for (i = 0; i < N; ++i) {
        float hl = fabsf(out8_a[i * CH8 + SPA_STEREO_UPMIX_CHANNEL_TFL]);
        float hr = fabsf(out8_a[i * CH8 + SPA_STEREO_UPMIX_CHANNEL_TFR]);
        assert(hl <= 0.295f && hr <= 0.295f);
        /* Diagonal bus bounds: 1.339 * |Ls/Rs| <= 32275 / 32768 = 0.985 */
        assert(1.3390f * fabsf(out8_a[i * CH8 + 4]) <= 0.986f);
        assert(1.3390f * fabsf(out8_a[i * CH8 + 5]) <= 0.986f);
    }

    /* 5. Low-frequency (< 500 Hz) rejection on height channels (matches R276/R277 HP 500 Hz). */
    for (i = 0; i < N; ++i) {
        double t = (double)i / 48000.0;
        in_f32[2 * i + 0] = 0.4f * sinf((float)(2.0 * 3.14159265 * 200.0 * t));
        in_f32[2 * i + 1] = -0.4f * sinf((float)(2.0 * 3.14159265 * 200.0 * t));
    }
    assert(spa_stereo_upmix_reset(&st_b) == SPA_STEREO_UPMIX_OK);
    for (f = 0; f < N; f += BLOCK) {
        size_t n = N - f < BLOCK ? N - f : BLOCK;
        assert(spa_stereo_upmix_process_gain_f32(&st_b, in_f32 + f * 2, n,
                                                 out8_a + f * CH8, n, NULL) == SPA_STEREO_UPMIX_OK);
    }
    {
        double e_fr = 0.0, e_ht = 0.0;
        for (i = N / 2; i < N; ++i) {
            e_fr += (double)out8_a[i * CH8 + 0] * out8_a[i * CH8 + 0] +
                    (double)out8_a[i * CH8 + 1] * out8_a[i * CH8 + 1];
            e_ht += (double)out8_a[i * CH8 + 6] * out8_a[i * CH8 + 6] +
                    (double)out8_a[i * CH8 + 7] * out8_a[i * CH8 + 7];
        }
        assert(sqrt(e_ht) < 0.02 * sqrt(e_fr));
    }

    /* 6. OFF bypass in 8ch mode zeros channels 2..7; stock_51 in 8ch emits zero height. */
    spa_stereo_upmix_set_level(&st_b, SPA_UPMIX_LEVEL_OFF);
    assert(spa_stereo_upmix_reset(&st_b) == SPA_STEREO_UPMIX_OK);
    for (f = 0; f < 4096; f += BLOCK) {
        size_t n = 4096 - f < BLOCK ? 4096 - f : BLOCK;
        assert(spa_stereo_upmix_process_gain_f32(&st_b, in_f32 + f * 2, n,
                                                 out8_a + f * CH8, n, NULL) == SPA_STEREO_UPMIX_OK);
    }
    for (i = 0; i < 4096; ++i)
        for (f = 2; f < CH8; ++f)
            assert(out8_a[i * CH8 + f] == 0.0f);

    spa_stereo_upmix_config_set_profile(&cfg_b, SPA_UPMIX_PROFILE_STOCK_51);
    spa_stereo_upmix_config_set_output_channels(&cfg_b, 8u);
    cfg_b.level = SPA_UPMIX_LEVEL_INTENSE;
    assert(spa_stereo_upmix_init(&st_a, &cfg_b) == SPA_STEREO_UPMIX_OK);
    assert(st_a._runtime._scene.height_gain == 0.0f);
    for (f = 0; f < 4096; f += BLOCK) {
        size_t n = 4096 - f < BLOCK ? 4096 - f : BLOCK;
        assert(spa_stereo_upmix_process_gain_f32(&st_a, in_f32 + f * 2, n,
                                                 out8_a + f * CH8, n, NULL) == SPA_STEREO_UPMIX_OK);
    }
    for (i = 0; i < 4096; ++i) {
        assert(out8_a[i * CH8 + SPA_STEREO_UPMIX_CHANNEL_TFL] == 0.0f);
        assert(out8_a[i * CH8 + SPA_STEREO_UPMIX_CHANNEL_TFR] == 0.0f);
    }
}

static void test_live_height_toggle_on_clear_512(void)
{
    enum { N = 4096, BLOCK = 512, CH8 = 8 };
    static struct spa_stereo_upmix st;
    static float in_f32[N * 2];
    static float out_on[N * CH8];
    static float out_off[N * CH8];
    static float out_re[N * CH8];
    struct spa_stereo_upmix_config cfg;
    size_t i, f;
    double e_on = 0.0, e_off = 0.0, e_re = 0.0, e_front_off = 0.0;

    /* Decorrelated wideband ambient signal above 1 kHz so height synthesis is strongly active. */
    for (i = 0; i < N; ++i) {
        double t = (double)i / 48000.0;
        in_f32[2 * i + 0] = 0.35f * sinf((float)(2.0 * 3.14159265 * 1400.0 * t)) +
                            0.20f * sinf((float)(2.0 * 3.14159265 * 3100.0 * t));
        in_f32[2 * i + 1] = -0.35f * sinf((float)(2.0 * 3.14159265 * 1400.0 * t)) +
                            0.20f * cosf((float)(2.0 * 3.14159265 * 2600.0 * t));
    }

    spa_stereo_upmix_default_config(&cfg);
    cfg.backend = SPA_STEREO_UPMIX_SCENE;
    cfg.level = SPA_UPMIX_LEVEL_NORMAL;
    spa_stereo_upmix_config_set_profile(&cfg, SPA_UPMIX_PROFILE_CLEAR_512);
    spa_stereo_upmix_config_set_output_channels(&cfg, CH8);
    assert(spa_stereo_upmix_init(&st, &cfg) == SPA_STEREO_UPMIX_OK);

    /* 1. Default height enabled -> non-zero TFL/TFR energy. */
    for (f = 0; f < N; f += BLOCK) {
        assert(spa_stereo_upmix_process_gain_f32(&st, in_f32 + f * 2, BLOCK,
                                                 out_on + f * CH8, BLOCK, NULL) == SPA_STEREO_UPMIX_OK);
    }
    for (i = N / 2; i < N; ++i) {
        e_on += (double)out_on[i * CH8 + 6] * out_on[i * CH8 + 6] +
                (double)out_on[i * CH8 + 7] * out_on[i * CH8 + 7];
    }
    assert(e_on > 1e-4);

    /* 2. Live height disable -> TFL/TFR drop to exact 0.0 while L/R keep playing. */
    spa_stereo_upmix_set_height_enabled(&st, 0);
    for (f = 0; f < N; f += BLOCK) {
        assert(spa_stereo_upmix_process_gain_f32(&st, in_f32 + f * 2, BLOCK,
                                                 out_off + f * CH8, BLOCK, NULL) == SPA_STEREO_UPMIX_OK);
    }
    for (i = N / 2; i < N; ++i) {
        e_front_off += (double)out_off[i * CH8 + 0] * out_off[i * CH8 + 0] +
                       (double)out_off[i * CH8 + 1] * out_off[i * CH8 + 1];
        e_off += (double)out_off[i * CH8 + 6] * out_off[i * CH8 + 6] +
                 (double)out_off[i * CH8 + 7] * out_off[i * CH8 + 7];
    }
    assert(e_front_off > 1e-2);
    assert(e_off == 0.0);

    /* 3. Live height re-enable -> TFL/TFR recover non-zero energy. */
    spa_stereo_upmix_set_height_enabled(&st, 1);
    for (f = 0; f < N; f += BLOCK) {
        assert(spa_stereo_upmix_process_gain_f32(&st, in_f32 + f * 2, BLOCK,
                                                 out_re + f * CH8, BLOCK, NULL) == SPA_STEREO_UPMIX_OK);
    }
    for (i = N / 2; i < N; ++i) {
        e_re += (double)out_re[i * CH8 + 6] * out_re[i * CH8 + 6] +
                (double)out_re[i * CH8 + 7] * out_re[i * CH8 + 7];
    }
    assert(e_re > 1e-4);
}

/* Transient-protected rear_floor: a dry centred hit over a quiet midband bed must not echo
 * loudly 12-25 ms later in Ls/Rs (was ~-15 dB on INTENSE before onset send ducking). */
static void test_rear_floor_suppresses_dry_hit_slap_echo(void)
{
    enum { N = 96000, BLOCK = 768, HIT = 56000, HIT_LEN = 320 };
    static struct spa_stereo_upmix st;
    static struct scene_mask_weights blob;
    static int16_t in[N * 2], out[N * TEST_CHANNELS];
    struct spa_stereo_upmix_config cfg;
    uint32_t seed = UINT32_C(0x534c4150);
    double hit_pk = 0.0, slap_pk = 0.0;
    size_t i, f, out_hit;

    for (i = 0; i < N; ++i) {
        double bed = 600.0 * sin(2.0 * 3.14159265358979 * 330.0 * (double)i / 48000.0);
        in[2 * i] = in[2 * i + 1] = (int16_t)lrint(bed);
    }
    for (i = 0; i < HIT_LEN; ++i) {
        double env = exp(-(double)i / 96.0);
        double n = ((double)((int32_t)(test_prng(&seed) >> 16) - 32768) / 32768.0);
        int16_t s = (int16_t)lrint(in[2 * (HIT + i)] + 18000.0 * env * n);
        in[2 * (HIT + i)] = in[2 * (HIT + i) + 1] = s;
        if (fabs((double)s) > hit_pk) hit_pk = fabs((double)s);
    }
    memcpy(blob.magic, SMASK_MAGIC, sizeof(blob.magic));
    blob.ch = SMASK_CH; blob.hidden = SMASK_HID; blob.n_out = SMASK_OUT;
    for (i = 0; i < SMASK_FEAT; ++i) blob.feat_std[i] = 1.0f;

    make_scene_config(&cfg, 0);
    spa_stereo_upmix_config_set_vehicle_scene(&cfg);
    spa_stereo_upmix_config_set_scene_mask_blob(&cfg, &blob, sizeof(blob));
    cfg.level = SPA_UPMIX_LEVEL_INTENSE;
    assert(spa_stereo_upmix_init(&st, &cfg) == SPA_STEREO_UPMIX_OK);
    for (f = 0; f < N; f += BLOCK) {
        size_t n = N - f < BLOCK ? N - f : BLOCK;
        assert(spa_stereo_upmix_process_s16(&st, in + f * 2, n, out + f * TEST_CHANNELS, n) == SPA_STEREO_UPMIX_OK);
    }
    out_hit = HIT + SPA_SCENE_LATENCY_FRAMES;
    for (i = out_hit + 480u; i < out_hit + 1200u; ++i) {
        double rl = fabs((double)out[i * TEST_CHANNELS + 4]);
        double rr = fabs((double)out[i * TEST_CHANNELS + 5]);
        if (rl > slap_pk) slap_pk = rl;
        if (rr > slap_pk) slap_pk = rr;
    }
    assert(hit_pk > 10000.0);
    assert(20.0 * log10((slap_pk + 1.0) / hit_pk) < -24.0);
}

/* Selective 3D height dome on clear_512: elevates wide antiphase shimmer cleanly into
 * decorrelated TFL/TFR while rejecting centred dry bursts by > 40 dB. */
static void test_clear_512_height_elevates_antiphase_and_rejects_dry_hits(void)
{
    enum { N = 48000, BLOCK = 768, CH8 = 8 };
    static struct spa_stereo_upmix st;
    static float in_anti[N * 2], in_mono[N * 2], out_anti[N * CH8], out_mono[N * CH8];
    struct spa_stereo_upmix_config cfg;
    uint32_t seed = UINT32_C(0x414e5449);
    double e_anti_ht = 0.0, e_anti_in = 0.0, e_mono_ht = 0.0, e_mono_in = 0.0;
    double hl_sq = 0.0, hr_sq = 0.0, cross = 0.0;
    size_t i, f;

    for (i = 0; i < N; ++i) {
        double t = (double)i / 48000.0;
        float s = 0.15f * sinf((float)(2.0 * 3.14159265 * 2400.0 * t)) +
                  0.12f * sinf((float)(2.0 * 3.14159265 * 4100.0 * t)) +
                  0.08f * ((float)((int32_t)(test_prng(&seed) >> 16) - 32768) / 32768.0f);
        in_anti[2 * i + 0] = s;
        in_anti[2 * i + 1] = -s;
        in_mono[2 * i + 0] = s;
        in_mono[2 * i + 1] = s;
    }
    spa_stereo_upmix_default_config(&cfg);
    cfg.backend = SPA_STEREO_UPMIX_SCENE;
    spa_stereo_upmix_config_set_vehicle_scene(&cfg);
    spa_stereo_upmix_config_set_profile(&cfg, SPA_UPMIX_PROFILE_CLEAR_512);
    spa_stereo_upmix_config_set_output_channels(&cfg, CH8);
    cfg.level = SPA_UPMIX_LEVEL_NORMAL;

    assert(spa_stereo_upmix_init(&st, &cfg) == SPA_STEREO_UPMIX_OK);
    for (f = 0; f < N; f += BLOCK) {
        size_t n = N - f < BLOCK ? N - f : BLOCK;
        assert(spa_stereo_upmix_process_gain_f32(&st, in_anti + f * 2, n, out_anti + f * CH8, n, NULL) == SPA_STEREO_UPMIX_OK);
    }
    assert(spa_stereo_upmix_reset(&st) == SPA_STEREO_UPMIX_OK);
    for (f = 0; f < N; f += BLOCK) {
        size_t n = N - f < BLOCK ? N - f : BLOCK;
        assert(spa_stereo_upmix_process_gain_f32(&st, in_mono + f * 2, n, out_mono + f * CH8, n, NULL) == SPA_STEREO_UPMIX_OK);
    }
    for (i = N / 2; i < N; ++i) {
        double al = out_anti[i * CH8 + 6], ar = out_anti[i * CH8 + 7];
        double ml = out_mono[i * CH8 + 6], mr = out_mono[i * CH8 + 7];
        e_anti_ht += al * al + ar * ar;
        e_anti_in += (double)in_anti[2 * i] * in_anti[2 * i] + (double)in_anti[2 * i + 1] * in_anti[2 * i + 1];
        e_mono_ht += ml * ml + mr * mr;
        e_mono_in += (double)in_mono[2 * i] * in_mono[2 * i] + (double)in_mono[2 * i + 1] * in_mono[2 * i + 1];
        hl_sq += al * al; hr_sq += ar * ar; cross += al * ar;
    }
    /* Antiphase shimmer elevates strongly (> -10 dB vs input), mono stays deeply below antiphase (> 15 dB gap),
     * and Schroeder all-passes decorrelate TFL vs TFR. */
    assert(10.0 * log10(e_anti_ht / (e_anti_in + 1e-12)) > -10.0);
    assert(10.0 * log10((e_anti_ht / (e_anti_in + 1e-12)) / (e_mono_ht / (e_mono_in + 1e-12))) > 15.0);
    assert(fabs(cross) / (sqrt(hl_sq * hr_sq) + 1e-12) < 0.30);
}

/* Tier 1.2: post-FIFO 960-sample raised-cosine height toggle must never hard-cut at a crest,
 * reaches exact 0.0 after 960 samples, and reverses smoothly mid-ramp. */
static void test_click_free_height_toggle_ramp(void)
{
    enum { N = 12288, BLOCK = 256, CH8 = SPA_STEREO_UPMIX_MAX_OUTPUT_CHANNELS };
    static struct spa_stereo_upmix st_ref, st_tog;
    static float in[N * 2], out_ref[N * CH8], out_tog[N * CH8];
    struct spa_stereo_upmix_config cfg;
    size_t i, f;
    float max_err = 0.0f;

    for (i = 0; i < N; ++i) {
        double t = (double)i / 48000.0;
        float s = (float)(0.25 * sin(2.0 * 3.14159265358979323846 * 1200.0 * t) +
                          0.18 * sin(2.0 * 3.14159265358979323846 * 2700.0 * t));
        in[2 * i] = s;
        in[2 * i + 1] = -s;
    }
    spa_stereo_upmix_default_config(&cfg);
    cfg.backend = SPA_STEREO_UPMIX_SCENE;
    spa_stereo_upmix_config_set_profile(&cfg, SPA_UPMIX_PROFILE_CLEAR_512);
    /* Setter order check: calling set_vehicle_scene AFTER set_profile(CLEAR_512) must keep bleed_cancel == 0. */
    spa_stereo_upmix_config_set_vehicle_scene(&cfg);
    assert(cfg.scene.bleed_cancel == 0.0f);
    spa_stereo_upmix_config_set_output_channels(&cfg, CH8);
    cfg.level = SPA_UPMIX_LEVEL_INTENSE;
    assert(spa_stereo_upmix_init(&st_ref, &cfg) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_init(&st_tog, &cfg) == SPA_STEREO_UPMIX_OK);

    for (f = 0; f < N; f += BLOCK) {
        /* Toggle OFF at f = 4096 (loud sustained crest), reverse back ON at f = 6144 (after settled zero),
         * then reverse mid-ramp OFF at f = 6400 (256 samples into rise). */
        if (f == 4096) spa_stereo_upmix_set_height_enabled(&st_tog, 0);
        if (f == 6144) spa_stereo_upmix_set_height_enabled(&st_tog, 1);
        if (f == 6400) spa_stereo_upmix_set_height_enabled(&st_tog, 0);
        assert(spa_stereo_upmix_process_gain_f32(&st_ref, in + f * 2, BLOCK, out_ref + f * CH8, BLOCK, NULL) == SPA_STEREO_UPMIX_OK);
        assert(spa_stereo_upmix_process_gain_f32(&st_tog, in + f * 2, BLOCK, out_tog + f * CH8, BLOCK, NULL) == SPA_STEREO_UPMIX_OK);
    }
    /* First sample after disable (4096) must track cosine ramp (w = 0.999997), NOT drop to zero! */
    assert(fabsf(out_ref[4096 * CH8 + 6]) > 0.01f);
    assert(fabsf(out_tog[4096 * CH8 + 6] - out_ref[4096 * CH8 + 6]) < 1e-4f);
    /* Settled OFF region (4096 + 960 .. 6143) must be exact 0.0f. */
    for (i = 4096 + 960; i < 6144; ++i) {
        assert(out_tog[i * CH8 + 6] == 0.0f && out_tog[i * CH8 + 7] == 0.0f);
    }
    /* Mid-ramp reversal (256 up, then 256 down -> exact zero at 6656). */
    for (i = 6656; i < N; ++i) {
        assert(out_tog[i * CH8 + 6] == 0.0f && out_tog[i * CH8 + 7] == 0.0f);
    }
    /* During fade-out (4096..5055), out_tog must match out_ref * raised_cosine(ramp) closely. */
    for (i = 0; i < 960; ++i) {
        uint32_t r = 959u - (uint32_t)i;
        float w = (r == 0u) ? 0.0f : 0.5f * (1.0f - cosf(3.14159265358979323846f * (float)r / 960.0f));
        float err = fabsf(out_tog[(4096 + i) * CH8 + 6] - out_ref[(4096 + i) * CH8 + 6] * w);
        if (err > max_err) max_err = err;
    }
    assert(max_err < 1e-4f);
}

/* Tier 1.3 + Tier 2: vocal posterior updates before output_quad (independent of centre_on),
 * closed section gate keeps C silent (no guitar-leak rescue), and mask_conf=0 fades semantics. */
static void test_vocal_posterior_zero_lag_and_gate_isolation(void)
{
    static struct scene_state sa, sb;
    struct scene_config cfg;
    static float voc[SMASK_BINS], oth[SMASK_BINS], own[SMASK_BINS];
    static scene_cpx XL[SCENE_BINS], XR[SCENE_BINS];
    int k, f;

    scene_config_defaults(&cfg);
    assert(scene_engine_init(&sa, &cfg) == 0);
    assert(scene_engine_init(&sb, &cfg) == 0);
    sa.height_gain = sb.height_gain = 0.85f;
    sa.centre_clean_matrix = sb.centre_clean_matrix = 1;
    for (k = 0; k < SMASK_BINS; ++k) { voc[k] = 0.95f; oth[k] = 0.05f; own[k] = 1.0f; }
    scene_engine_set_mask(&sa, oth, voc, SMASK_BINS);
    scene_engine_set_mask(&sb, oth, voc, SMASK_BINS);
    scene_engine_set_vocal(&sa, voc, oth, own, SMASK_BINS, 1.0f); /* centre ON */
    scene_engine_set_vocal(&sb, voc, oth, own, SMASK_BINS, 0.0f); /* centre OFF */
    memset(XL, 0, sizeof(XL));
    memset(XR, 0, sizeof(XR));
    for (k = 16; k < 120; ++k) {
        XL[k].re = 10.0f; XL[k].im = 2.0f;
        XR[k].re = 9.8f;  XR[k].im = 1.9f;
    }
    /* Frame 0: e_voc must already be non-zero (> 0.1) on the very first frame (zero lag),
     * and height spectrum htL/htR must be identical regardless of centre_on! */
    scene_engine_frame(&sa, XL, XR, 0);
    scene_engine_frame(&sb, XL, XR, 0);
    assert(sa.e_voc[32] > 0.1f && fabsf(sa.e_voc[32] - sb.e_voc[32]) < 1e-6f);
    for (k = 0; k < SCENE_BINS; ++k) {
        assert(fabsf(sa.htL[k].re - sb.htL[k].re) < 1e-6f);
        assert(fabsf(sa.htR[k].re - sb.htR[k].re) < 1e-6f);
    }

    /* Closed section gate (gate_g == 0, gate_state == 0) must keep C exact zero (no guitar rescue). */
    sa.gate_g = 0.0f;
    sa.gate_state = 0;
    sa.gate_on = 0; /* hold gate closed */
    scene_engine_frame(&sa, XL, XR, 1);
    for (k = 0; k < SCENE_BINS; ++k)
        assert(sa.ctrX[k].re == 0.0f && sa.ctrX[k].im == 0.0f);

    /* mask_conf == 0 must fade semantic instrument sends & centre to zero. */
    sa.gate_g = 1.0f;
    sa.mask_conf = 0.0f;
    for (f = 2; f <= 6; ++f) scene_engine_frame(&sa, XL, XR, f);
    for (k = 0; k < SCENE_BINS; ++k)
        assert(sa.ctrX[k].re == 0.0f && sa.ctrX[k].im == 0.0f);

    /* C-only asymmetric split smoother: faster onset attack & faster voice->guitar collapse
     * than height e_voc, with soft floor zeroing tiny residuals and clean split->plain reset. */
    assert(scene_engine_init(&sa, &cfg) == 0);
    sa.height_gain = 0.85f;
    sa.centre_clean_matrix = 1;
    scene_engine_set_mask(&sa, oth, voc, SMASK_BINS);
    scene_engine_set_vocal(&sa, voc, oth, own, SMASK_BINS, 1.0f);
    scene_engine_set_vocal_split(&sa, voc, SMASK_BINS, 1);
    scene_engine_frame(&sa, XL, XR, 0);
    assert(sa.e_voc_c[32] > sa.e_voc[32] + 0.20f);
    assert(sa.e_split_band > 0.40f);
    for (f = 1; f <= 30; ++f) scene_engine_frame(&sa, XL, XR, f);
    for (k = 0; k < SMASK_BINS; ++k) voc[k] = 0.005f;
    scene_engine_set_vocal_split(&sa, voc, SMASK_BINS, 1);
    for (f = 31; f <= 125; ++f) scene_engine_frame(&sa, XL, XR, f);
    assert(sa.e_voc_c[32] < 0.02f && sa.e_voc[32] > 0.10f);
    assert(sa.ctrX[32].re == 0.0f && sa.ctrX[32].im == 0.0f);
    scene_engine_set_vocal_split(&sa, NULL, 0, 0);
    assert(sa.e_voc_c[32] == 0.0f && sa.e_split_band == 0.0f);

    /* Zero-confidence worker cooldown recovery: voice -> 188 zero-conf hops -> zero split over
     * coherent guitar must NOT revive stale pre-cooldown C energy! */
    for (k = 0; k < SMASK_BINS; ++k) voc[k] = 1.0f;
    scene_engine_set_vocal(&sa, voc, oth, own, SMASK_BINS, 1.0f);
    scene_engine_set_vocal_split(&sa, voc, SMASK_BINS, 1);
    sa.mask_conf = 1.0f;
    for (f = 0; f < 30; ++f) scene_engine_frame(&sa, XL, XR, f);
    assert(sa.e_voc_c[32] > 0.8f && sa.e_split_band > 0.8f);
    sa.mask_conf = 0.0f;
    for (f = 30; f < 218; ++f) scene_engine_frame(&sa, XL, XR, f);
    assert(sa.e_voc_c[32] < 1e-4f && sa.e_split_band < 1e-4f);
    for (k = 0; k < SMASK_BINS; ++k) voc[k] = 0.0f;
    scene_engine_set_vocal_split(&sa, voc, SMASK_BINS, 1);
    sa.mask_conf = 0.10117477f;
    scene_engine_frame(&sa, XL, XR, 218);
    assert(sa.ctrX[32].re == 0.0f && sa.ctrX[32].im == 0.0f);

    /* Standalone plain vocal frame (without explicit NULL split) must also clear dormant split history. */
    for (k = 0; k < SMASK_BINS; ++k) voc[k] = 1.0f;
    sa.mask_conf = 1.0f;
    scene_engine_set_vocal(&sa, voc, oth, own, SMASK_BINS, 1.0f);
    scene_engine_set_vocal_split(&sa, voc, SMASK_BINS, 1);
    for (f = 219; f < 249; ++f) scene_engine_frame(&sa, XL, XR, f);
    assert(sa.e_voc_c[32] > 0.8f);
    scene_engine_set_vocal(&sa, voc, oth, own, SMASK_BINS, 1.0f); /* plain frame */
    scene_engine_frame(&sa, XL, XR, 249);
    assert(sa.e_voc_c[32] == 0.0f && sa.e_split_band == 0.0f);
}

/* Tier 1.5: dedicated 4-channel native 5.1->5.1.2 extractor (native_height.h):
 * - L == -Ls opposite polarity produces real surround height (old 0.5*(L+Ls) fold gave 0)
 * - C-only, LFE-only, and centred mono produce silence
 * - Linked -6.38 dBFS rail clamps extreme overload; live toggle ramps cleanly to exact 0.0 */
static void test_native_4ch_height_extractor(void)
{
    enum { N = 8192, BLOCK = 512, CH8 = SPA_STEREO_UPMIX_MAX_OUTPUT_CHANNELS };
    static struct spa_native_height nh;
    static float src[N * CH8], out[N * CH8], gain[BLOCK];
    uint32_t seed = 0x12345678u;
    size_t i, f;
    double e_opp = 0.0, e_c = 0.0, e_mono = 0.0;
    float max_peak = 0.0f;

    spa_native_height_init(&nh, 0u);
    for (i = 0; i < BLOCK; ++i) gain[i] = 1.0f;

    /* 1. Opposite polarity L = -Ls, R = -Rs with independent L vs R noise */
    memset(src, 0, sizeof(src));
    for (i = 0; i < N; ++i) {
        float nl = ((float)(test_prng(&seed) >> 8) / 8388608.0f - 1.0f) * 0.25f;
        float nr = ((float)(test_prng(&seed) >> 8) / 8388608.0f - 1.0f) * 0.25f;
        src[i * CH8 + 0] = nl;  src[i * CH8 + 1] = nr;
        src[i * CH8 + 4] = -nl; src[i * CH8 + 5] = -nr;
    }
    for (f = 0; f < N; f += BLOCK)
        spa_native_height_process_f32(&nh, src + f * CH8, CH8, BLOCK, gain, 1, out + f * CH8);
    for (i = N / 2; i < N; ++i)
        e_opp += (double)out[i * CH8 + 6] * out[i * CH8 + 6] + (double)out[i * CH8 + 7] * out[i * CH8 + 7];
    assert(e_opp > 1.0); /* strong surround height preserved despite L == -Ls */

    /* 2. C-only + LFE-only must be exact digital zero */
    spa_native_height_reset(&nh);
    memset(src, 0, sizeof(src));
    for (i = 0; i < N; ++i) {
        float s = 0.5f * sinf(2.0f * 3.14159265f * 1000.0f * (float)i / 48000.0f);
        src[i * CH8 + 2] = s;
        src[i * CH8 + 3] = s;
    }
    for (f = 0; f < N; f += BLOCK)
        spa_native_height_process_f32(&nh, src + f * CH8, CH8, BLOCK, gain, 1, out + f * CH8);
    for (i = 0; i < N; ++i)
        e_c += fabsf(out[i * CH8 + 6]) + fabsf(out[i * CH8 + 7]);
    assert(e_c == 0.0);

    /* 3. Identical centred mono (L == R, Ls == Rs) must be rejected deeply (< 1e-4 energy) */
    spa_native_height_reset(&nh);
    memset(src, 0, sizeof(src));
    for (i = 0; i < N; ++i) {
        float s = 0.3f * sinf(2.0f * 3.14159265f * 1200.0f * (float)i / 48000.0f);
        src[i * CH8 + 0] = s; src[i * CH8 + 1] = s;
        src[i * CH8 + 4] = s; src[i * CH8 + 5] = s;
    }
    for (f = 0; f < N; f += BLOCK)
        spa_native_height_process_f32(&nh, src + f * CH8, CH8, BLOCK, gain, 1, out + f * CH8);
    for (i = N / 2; i < N; ++i)
        e_mono += (double)out[i * CH8 + 6] * out[i * CH8 + 6] + (double)out[i * CH8 + 7] * out[i * CH8 + 7];
    assert(e_mono < 1e-6);

    /* 4. Overload guard (-6.38 dBFS rail) + click-free disable to exact 0.0 */
    spa_native_height_reset(&nh);
    memset(src, 0, sizeof(src));
    for (i = 0; i < N; ++i) {
        float nl = ((float)(test_prng(&seed) >> 8) / 8388608.0f - 1.0f) * 1.5f;
        src[i * CH8 + 4] = nl;
        src[i * CH8 + 5] = -nl;
    }
    for (f = 0; f < N; f += BLOCK) {
        int want = (f < 4096) ? 1 : 0;
        spa_native_height_process_f32(&nh, src + f * CH8, CH8, BLOCK, gain, want, out + f * CH8);
    }
    for (i = 0; i < N; ++i) {
        float al = fabsf(out[i * CH8 + 6]), ar = fabsf(out[i * CH8 + 7]);
        if (al > max_peak) max_peak = al;
        if (ar > max_peak) max_peak = ar;
    }
    assert(max_peak <= SPA_NH_GUARD_LIMIT + 1e-5f);
    for (i = 4096 + SPA_NH_RAMP_FRAMES; i < N; ++i) {
        assert(out[i * CH8 + 6] == 0.0f && out[i * CH8 + 7] == 0.0f);
    }

    /* 5. Oversized block (2048 frames) must match 512-frame chunks bit-for-bit (internal chunking). */
    {
        static struct spa_native_height nh_big;
        static float out_big[N * CH8], gain_big[2048];
        spa_native_height_reset(&nh);
        spa_native_height_init(&nh_big, 0u);
        for (i = 0; i < 2048; ++i) gain_big[i] = 1.0f;
        for (f = 0; f < N; f += BLOCK)
            spa_native_height_process_f32(&nh, src + f * CH8, CH8, BLOCK, gain, 1, out + f * CH8);
        for (f = 0; f < N; f += 2048)
            spa_native_height_process_f32(&nh_big, src + f * CH8, CH8, 2048, gain_big, 1, out_big + f * CH8);
        for (i = 0; i < N; ++i) {
            assert(out[i * CH8 + 6] == out_big[i * CH8 + 6]);
            assert(out[i * CH8 + 7] == out_big[i * CH8 + 7]);
        }
    }
}

/* Tier 2.3 + I4/I6: clear_512 is bit-exact across block partitions (1, 255, 768) and
 * its headroom controller recovers cleanly from overload back to unity on quiet input. */
static void test_clear_512_block_invariance_and_headroom_recovery(void)
{
    enum { N = 4096, CH8 = SPA_STEREO_UPMIX_MAX_OUTPUT_CHANNELS };
    static struct spa_stereo_upmix sa, sb, sc;
    static float in[N * 2], oa[N * CH8], ob[N * CH8], oc[N * CH8];
    static float loud[512 * 2], quiet[512 * 2], tmp[512 * CH8], g_loud[512];
    struct spa_stereo_upmix_config cfg;
    uint32_t seed = 0x51251200u;
    size_t i, f;

    spa_stereo_upmix_default_config(&cfg);
    cfg.backend = SPA_STEREO_UPMIX_SCENE;
    spa_stereo_upmix_config_set_vehicle_scene(&cfg);
    spa_stereo_upmix_config_set_profile(&cfg, SPA_UPMIX_PROFILE_CLEAR_512);
    spa_stereo_upmix_config_set_output_channels(&cfg, CH8);
    cfg.level = SPA_UPMIX_LEVEL_INTENSE;
    spa_stereo_upmix_config_set_lfe(&cfg, 1);

    for (i = 0; i < N * 2; ++i)
        in[i] = ((float)(test_prng(&seed) >> 8) / 8388608.0f - 1.0f) * 0.65f;

    assert(spa_stereo_upmix_init(&sa, &cfg) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_init(&sb, &cfg) == SPA_STEREO_UPMIX_OK);
    assert(spa_stereo_upmix_init(&sc, &cfg) == SPA_STEREO_UPMIX_OK);

    for (f = 0; f < N; ++f)
        assert(spa_stereo_upmix_process_gain_f32(&sa, in + f * 2, 1, oa + f * CH8, 1, NULL) == SPA_STEREO_UPMIX_OK);
    for (f = 0; f < N; f += 255) {
        size_t n = (N - f < 255) ? (N - f) : 255;
        assert(spa_stereo_upmix_process_gain_f32(&sb, in + f * 2, n, ob + f * CH8, n, NULL) == SPA_STEREO_UPMIX_OK);
    }
    for (f = 0; f < N; f += 768) {
        size_t n = (N - f < 768) ? (N - f) : 768;
        assert(spa_stereo_upmix_process_gain_f32(&sc, in + f * 2, n, oc + f * CH8, n, NULL) == SPA_STEREO_UPMIX_OK);
    }
    assert(memcmp(oa, ob, sizeof(oa)) == 0);
    assert(memcmp(oa, oc, sizeof(oa)) == 0);

    /* Overload for 4 s at +6 dB, then quiet 1% for 10 s -> _bus_tx drops < 0.7 then recovers > 0.99. */
    assert(spa_stereo_upmix_init(&sa, &cfg) == SPA_STEREO_UPMIX_OK);
    for (i = 0; i < 512; ++i) g_loud[i] = 2.0f;
    for (f = 0; f < 4 * 48000 / 512; ++f) {
        for (i = 0; i < 1024; ++i)
            loud[i] = ((float)(test_prng(&seed) >> 8) / 8388608.0f - 1.0f);
        assert(spa_stereo_upmix_process_gain_f32(&sa, loud, 512, tmp, 512, g_loud) == SPA_STEREO_UPMIX_OK);
    }
    assert(sa._runtime._bus_tx < 0.70f);
    for (i = 0; i < 1024; ++i) quiet[i] = 0.01f * loud[i];
    for (f = 0; f < 10 * 48000 / 512; ++f)
        assert(spa_stereo_upmix_process_gain_f32(&sa, quiet, 512, tmp, 512, NULL) == SPA_STEREO_UPMIX_OK);
    assert(sa._runtime._bus_tx > 0.99f && sa._runtime._bus_floor_yield > 0.99f);
}

/* Tier 2.1: worker sequence-gap discontinuity detection cleanly resets GRU history. */
static void test_worker_discontinuity_detection(void)
{
    static struct scene_mask_weights blob;
    static struct spa_scene_mask_worker w;
    static float in512[SMASK_HOP * 2];
    const struct spa_scene_mask_provider *p;
    struct spa_scene_mask_worker_stats st;
    unsigned i;

    memset(&blob, 0, sizeof(blob));
    memcpy(blob.magic, SMASK_MAGIC, sizeof(blob.magic));
    blob.ch = SMASK_CH; blob.hidden = SMASK_HID; blob.n_out = SMASK_OUT;
    for (i = 0; i < SMASK_FEAT; ++i) blob.feat_std[i] = 1.0f;
    memset(in512, 0, sizeof(in512));

    assert(spa_scene_mask_worker_start(&w, &blob, 1u, SPA_SCENE_MASK_WORKER_NO_THREAD) == 0);
    p = spa_scene_mask_worker_provider(&w);
    assert(p && p->submit(p->context, 1u, 1u, in512) == 1);
    assert(spa_scene_mask_worker_step(&w) == 1);
    /* Skip sequence 2 -> submit sequence 3: worker must detect discontinuity and reset net. */
    assert(p->submit(p->context, 1u, 3u, in512) == 1);
    assert(spa_scene_mask_worker_step(&w) == 1);
    spa_scene_mask_worker_get_stats(&w, &st);
    assert(st.discontinuities == 1u);
    spa_scene_mask_worker_stop(&w);
}

int main(void)
{
    test_sound_memory();
    test_default_validation_and_fail_closed();
    test_off_is_exact_and_overlap_safe();
    test_lfe_v2_phase_frequency_and_cabin_bounds();
    test_door_relief_band();
    test_corrected_guard_extremes();
    test_guard_limits_without_clipping();
    test_scene_backend_smoke();
    test_scene_mask_level_invariant();
    test_scene_mask_worker();
    test_scene_levels();
    test_scene_vehicle_refinements();
    test_rear_dynamics_hold_the_attack();
    test_rear_floor_fills_a_narrow_passage();
    test_rear_trim_keeps_the_front_on_a_loud_master();
    test_centre_keeps_headroom_until_the_gain();
    test_centre_spillover_avoids_mix_ducking_and_clipping();
    test_s32_preserves_24bit_precision_and_cabin_bounds();
    test_inst_transfer_conserves_mid_eligibility_power();
    test_bleed_cancel_uses_post_centre_front();
    test_guard_absorbs_rear_overload_mostly_in_rear();
    test_intense_keeps_front_width_and_leaves_normal_exact();
    test_rear_preecho_bounded_before_hit();
    test_rear_floor_decorrelates_delays_and_yields_to_guard();
    test_sub_bound_follows_low_band_not_broadband_guitars();
    test_rear_rail_peak_never_reaches_linked_stage();
    test_centre_spill_triggers_on_bus2();
    test_centre_trim_yields_the_move_when_bus2_binds();
    test_track_change_ends_the_centre_trim_wait();
    test_centre_gate_holds_a_wall_phantom_and_leaves_a_voice_on_c();
    test_centre_gate_state_resets_on_track_change_and_reset();
    test_top_ceilings_protect_centre_and_above_10k();
    test_intense_place_commit_places_decisively_without_vocal_leak_or_chatter();
    test_reset_off_wake_and_nonfinite_gain();
    test_vocal_net_runtime_and_worker_row();
    test_scene_lookahead_programme_gain();
    test_upmix_profiles_stock_51_and_clear_512();
    test_live_height_toggle_on_clear_512();
    test_rear_floor_suppresses_dry_hit_slap_echo();
    test_clear_512_height_elevates_antiphase_and_rejects_dry_hits();
    test_click_free_height_toggle_ramp();
    test_vocal_posterior_zero_lag_and_gate_isolation();
    test_native_4ch_height_extractor();
    test_clear_512_block_invariance_and_headroom_recovery();
    test_worker_discontinuity_detection();
    puts("stereo_upmix_test: OK (validation, OFF bypass, LFE V2 + cabin guard, centre spillover, S32 24-bit precision, SCENE smoke, mask worker, levels, vehicle refinements, stock_51/clear_512 profiles, live height toggle, transient rear floor, selective 5.1.2 height, click-free ramp, vocal gate isolation, native 4ch height, clear block invariance + headroom recovery, worker discontinuity)");
    return 0;
}
