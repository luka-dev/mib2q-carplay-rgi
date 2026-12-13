/*
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */

#include "audio/spatial_downmix.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

static void test_matrix(void)
{
    const int16_t input[8] = { 100, -200, 300, 1000, 400, -500, 600, -800 };
    int16_t output[6] = { 0 };
    const int16_t expected[6] = { 100, -200, 300, 500, 700, -900 };

    assert(spa_downmix_5_1_2_s16(input, 1, output) == 6);
    assert(memcmp(output, expected, sizeof(expected)) == 0);
}

static void test_saturation(void)
{
    const int16_t input[8] = {
        0, 0, 0, -32768,
        30000, -30000, 10000, -10000
    };
    int16_t output[6] = { 0 };

    assert(spa_downmix_5_1_2_s16(input, 1, output) == 6);
    assert(output[3] == -16384);
    assert(output[4] == 32767);
    assert(output[5] == -32768);
}

static void test_exact_in_place(void)
{
    int16_t samples[16] = {
        1, 2, 3, 4, 5, 6, 8, 10,
        -1, -2, -3, -4, -5, -6, -8, -10
    };
    const int16_t expected[12] = {
        1, 2, 3, 2, 9, 11,
        -1, -2, -3, -2, -9, -11
    };

    assert(spa_downmix_5_1_2_s16(samples, 2, samples) == 12);
    assert(memcmp(samples, expected, sizeof(expected)) == 0);
}

static void test_drop_in_place(void)
{
    int16_t samples[16] = {
        1, 2, 3, 4, 5, 6, 700, 800,
        -1, -2, -3, -4, -5, -6, -700, -800
    };
    const int16_t expected[12] = {
        1, 2, 3, 4, 5, 6,
        -1, -2, -3, -4, -5, -6
    };

    assert(spa_drop_5_1_2_s16(samples, 2, samples) == 12);
    assert(memcmp(samples, expected, sizeof(expected)) == 0);
}

static void test_reorder(void)
{
    /* decoder slots C L R Ls Rs LFE tagged by value */
    const int16_t input[6] = { 300, 100, -200, 400, -500, 1000 };
    const int16_t expected[6] = { 100, -200, 300, 1000, 400, -500 };
    int16_t output[6] = { 0 };

    assert(spa_reorder_5_1_decoder_to_declared_s16(input, 1, output) == 6);
    assert(memcmp(output, expected, sizeof(expected)) == 0);
}

static void test_reorder_in_place(void)
{
    int16_t samples[12] = {
        300, 100, -200, 400, -500, 1000,
        -300, -100, 200, -400, 500, -1000
    };
    const int16_t expected[12] = {
        100, -200, 300, 1000, 400, -500,
        -100, 200, -300, -1000, -400, 500
    };

    assert(spa_reorder_5_1_decoder_to_declared_s16(samples, 2, samples) == 12);
    assert(memcmp(samples, expected, sizeof(expected)) == 0);
}

/* The reorder feeds the fold: a decoder-order 5.1 frame padded with heights
 * must land on the same speakers the fold expects. */
static void test_reorder_then_downmix(void)
{
    const int16_t decoded[6] = { 300, 100, -200, 400, -500, 1000 };
    int16_t declared[8] = { 0 };
    int16_t folded[6] = { 0 };
    const int16_t expected[6] = { 100, -200, 300, 500, 400, -500 };

    assert(spa_reorder_5_1_decoder_to_declared_s16(decoded, 1, declared) == 6);
    declared[6] = 0;
    declared[7] = 0;
    assert(spa_downmix_5_1_2_s16(declared, 1, folded) == 6);
    assert(memcmp(folded, expected, sizeof(expected)) == 0);
}

static void test_cookie_resolved_pcm_kind(void)
{
    static const int setup_indices[2] = { 65, 23 };
    size_t setup;

    /* The classifier deliberately has no negotiated-index argument.  SETUP can
     * remain 65 while an AAC cookie resolves to stereo, or remain 23 while an
     * APAC cookie resolves to native 5.1. */
    assert(spa_classify_decoded_pcm(0, 2, 48000, 0) ==
           SPA_DECODED_PCM_STEREO);
    assert(spa_classify_decoded_pcm(1, 2, 48000, 0x12345678) ==
           SPA_DECODED_PCM_STEREO);
    assert(spa_classify_decoded_pcm(1, 6, 48000,
                                    SPA_APAC_5_1_LAYOUT_TAG) ==
           SPA_DECODED_PCM_APAC_5_1);
    assert(spa_classify_decoded_pcm(1, 8, 48000,
                                    SPA_APAC_5_1_2_LAYOUT_TAG) ==
           SPA_DECODED_PCM_APAC_5_1_2);

    assert(spa_classify_decoded_pcm(0, 6, 48000,
                                    SPA_APAC_5_1_LAYOUT_TAG) ==
           SPA_DECODED_PCM_OTHER);
    assert(spa_classify_decoded_pcm(1, 6, 48000, 0) ==
           SPA_DECODED_PCM_OTHER);
    assert(spa_classify_decoded_pcm(1, 8, 44100,
                                    SPA_APAC_5_1_2_LAYOUT_TAG) ==
           SPA_DECODED_PCM_OTHER);

    /* Both switch directions use the same cookie-resolved decisions.  The
     * loop's SETUP value is intentionally absent from the classifier/action
     * calls: it may stay stale for the lifetime of the type-103 session. */
    for (setup = 0; setup < sizeof(setup_indices) / sizeof(setup_indices[0]);
         setup++) {
        enum spa_decoded_pcm_kind kind;
        assert(setup_indices[setup] == 65 || setup_indices[setup] == 23);

        kind = spa_classify_decoded_pcm(0, 2, 48000, 0);
        assert(spa_select_decoded_pcm_action(kind, 2, 6, 48000) ==
               SPA_DECODED_PCM_ACTION_STEREO_UPMIX);

        kind = spa_classify_decoded_pcm(1, 6, 48000,
                                        SPA_APAC_5_1_LAYOUT_TAG);
        assert(spa_select_decoded_pcm_action(kind, 6, 6, 48000) ==
               SPA_DECODED_PCM_ACTION_REORDER_5_1);

        kind = spa_classify_decoded_pcm(1, 8, 48000,
                                        SPA_APAC_5_1_2_LAYOUT_TAG);
        assert(spa_select_decoded_pcm_action(kind, 8, 6, 48000) ==
               SPA_DECODED_PCM_ACTION_GENERIC);
    }

    assert(spa_select_decoded_pcm_action(SPA_DECODED_PCM_STEREO,
                                         2, 8, 48000) ==
           SPA_DECODED_PCM_ACTION_STEREO_UPMIX);
    assert(spa_select_decoded_pcm_action(SPA_DECODED_PCM_STEREO,
                                         2, 4, 48000) ==
           SPA_DECODED_PCM_ACTION_GENERIC);
    assert(spa_select_decoded_pcm_action(SPA_DECODED_PCM_STEREO,
                                         2, 6, 44100) ==
           SPA_DECODED_PCM_ACTION_GENERIC);
}

static void test_f32_reorder_and_downmix(void)
{
    const float dec_f32[6] = { 1.30f, 0.25f, -0.50f, 1.10f, -1.10f, 0.75f };
    float out_f32[6] = { 0 };
    float dmx_f32[8] = { 0.8f, -0.8f, 1.2f, 0.6f, 0.9f, -0.9f, 0.8f, -0.8f };
    float drop_buf[8] = { 0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f, 7.7f, 8.8f };
    const float drop_exp[6] = { 0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f };

    /* Float32 reorder and 5.1.2 downmix preserve > 0 dBFS headroom unclipped */
    assert(spa_reorder_5_1_decoder_to_declared_f32(dec_f32, 1, out_f32) == 6);
    assert(out_f32[0] == 0.25f && out_f32[1] == -0.50f && out_f32[2] == 1.30f);
    assert(out_f32[3] == 0.75f && out_f32[4] == 1.10f && out_f32[5] == -1.10f);

    assert(spa_downmix_5_1_2_f32(dmx_f32, 1, dmx_f32) == 6);
    assert(dmx_f32[2] == 1.2f && dmx_f32[3] == 0.3f);
    assert(dmx_f32[4] > 1.29f && dmx_f32[5] < -1.29f); /* unclipped 0.9 + 0.5*0.8 = 1.3 */

    assert(spa_drop_5_1_2_f32(drop_buf, 1, drop_buf) == 6);
    assert(memcmp(drop_buf, drop_exp, sizeof(drop_exp)) == 0);
}

static double measure_hbm_db(double freq_hz, int side)
{
    spa_height_bass_mgmt_state_t st;
    float buf[4096 * 8];
    const double two_pi = 6.28318530717958647692;
    size_t i;
    double sum_sq_out = 0.0, sum_sq_in = 0.0;

    spa_height_bass_mgmt_reset(&st);
    memset(buf, 0, sizeof(buf));
    for (i = 0; i < 4096; i++) {
        float s = (float)(0.5 * sin(two_pi * freq_hz * (double)i / 48000.0));
        buf[i * 8 + 6 + side] = s;
    }
    assert(spa_height_bass_mgmt_5_1_2_f32(&st, buf, 4096) == 4096u * 8u);
    /* Measure settled second half (frames 2048..4095) and verify channel isolation */
    for (i = 2048; i < 4096; i++) {
        const float *f = buf + i * 8;
        float expected_h = (float)(0.5 * sin(two_pi * freq_hz * (double)i / 48000.0));
        assert(f[6 + side] == expected_h); /* TopL/TopR untouched */
        assert(f[1 - side] == 0.0f);       /* opposite front untouched */
        assert(f[2] == 0.0f && f[3] == 0.0f && f[4] == 0.0f && f[5] == 0.0f);
        assert(f[6 + (1 - side)] == 0.0f);
        sum_sq_out += (double)f[side] * (double)f[side];
        sum_sq_in  += (double)expected_h * (double)expected_h;
    }
    return 10.0 * log10((sum_sq_out + 1e-30) / sum_sq_in);
}

static void test_height_bass_mgmt(void)
{
    spa_height_bass_mgmt_state_t st;
    float nan_frame[8] = { 0.25f, -0.25f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f / 0.0f, 0.0f };
    float clean_frame[8] = { 0.1f, 0.2f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
    double db80, db150, db450, db1000, db1500, db2000, db4000;

    assert(spa_height_bass_mgmt_5_1_2_f32(0, clean_frame, 1) == 0);
    assert(spa_height_bass_mgmt_5_1_2_f32(&st, 0, 1) == 0);

    db80   = measure_hbm_db(80.0,   0);
    db150  = measure_hbm_db(150.0,  1);
    db450  = measure_hbm_db(450.0,  0);
    db1000 = measure_hbm_db(1000.0, 1);
    db1500 = measure_hbm_db(1500.0, 0);
    db2000 = measure_hbm_db(2000.0, 1);
    db4000 = measure_hbm_db(4000.0, 0);

    assert(db80   > -0.1  && db80   <  0.05);
    assert(db150  > -0.25 && db150  <  0.05);
    assert(db450  > -6.2  && db450  < -5.8);  /* exact LR4 -6.0 dB @ 450 Hz */
    assert(db1000 < -27.5);                   /* > 28 dB ceiling isolation @ 1 kHz */
    assert(db1500 < -41.5);                   /* > 42 dB isolation @ 1.5 kHz */
    assert(db2000 < -51.5);                   /* > 52 dB isolation @ 2 kHz */
    assert(db4000 < -75.0);                   /* > 76 dB isolation @ 4 kHz */

    /* Non-finite TopL must not poison filter state or L output */
    spa_height_bass_mgmt_reset(&st);
    assert(spa_height_bass_mgmt_5_1_2_f32(&st, nan_frame, 1) == 8);
    assert(isfinite(nan_frame[0]) && nan_frame[0] == 0.25f);
    assert(spa_height_bass_mgmt_5_1_2_f32(&st, clean_frame, 1) == 8);
    assert(isfinite(clean_frame[0]) && clean_frame[0] == 0.1f);
}

int main(void)
{
    int16_t sink = 0;
    float sinkf = 0.0f;

    assert(spa_downmix_5_1_2_s16(0, 1, &sink) == 0);
    assert(spa_downmix_5_1_2_s16(&sink, 1, 0) == 0);
    assert(spa_drop_5_1_2_s16(0, 1, &sink) == 0);
    assert(spa_drop_5_1_2_s16(&sink, 1, 0) == 0);
    assert(spa_reorder_5_1_decoder_to_declared_s16(0, 1, &sink) == 0);
    assert(spa_reorder_5_1_decoder_to_declared_s16(&sink, 1, 0) == 0);
    assert(spa_downmix_5_1_2_f32(0, 1, &sinkf) == 0);
    assert(spa_downmix_5_1_2_f32(&sinkf, 1, 0) == 0);
    assert(spa_drop_5_1_2_f32(0, 1, &sinkf) == 0);
    assert(spa_drop_5_1_2_f32(&sinkf, 1, 0) == 0);
    assert(spa_reorder_5_1_decoder_to_declared_f32(0, 1, &sinkf) == 0);
    assert(spa_reorder_5_1_decoder_to_declared_f32(&sinkf, 1, 0) == 0);
    test_matrix();
    test_saturation();
    test_exact_in_place();
    test_drop_in_place();
    test_reorder();
    test_reorder_in_place();
    test_reorder_then_downmix();
    test_cookie_resolved_pcm_kind();
    test_f32_reorder_and_downmix();
    test_height_bass_mgmt();
    return 0;
}
