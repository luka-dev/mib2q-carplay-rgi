/*
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */

#include "spatial_downmix.h"

#include <limits.h>
#include <math.h>
#include <string.h>

static int16_t spa_saturate_s16(int32_t value)
{
    if (value > INT16_MAX) return INT16_MAX;
    if (value < INT16_MIN) return INT16_MIN;
    return (int16_t)value;
}

enum spa_decoded_pcm_kind spa_classify_decoded_pcm(int codec_is_apac,
                                                    uint32_t channels,
                                                    uint32_t sample_rate,
                                                    uint32_t channel_layout_tag)
{
    if (sample_rate != 48000u) return SPA_DECODED_PCM_OTHER;
    if (channels == 2u) return SPA_DECODED_PCM_STEREO;
    if (!codec_is_apac) return SPA_DECODED_PCM_OTHER;
    if (channels == SPA_PCM_5_1_CHANNELS &&
        channel_layout_tag == SPA_APAC_5_1_LAYOUT_TAG)
        return SPA_DECODED_PCM_APAC_5_1;
    if (channels == SPA_PCM_5_1_2_CHANNELS &&
        channel_layout_tag == SPA_APAC_5_1_2_LAYOUT_TAG)
        return SPA_DECODED_PCM_APAC_5_1_2;
    return SPA_DECODED_PCM_OTHER;
}

enum spa_decoded_pcm_action spa_select_decoded_pcm_action(
    enum spa_decoded_pcm_kind kind, uint32_t source_channels,
    uint32_t output_channels, uint32_t sample_rate)
{
    if (kind == SPA_DECODED_PCM_STEREO && source_channels == 2u &&
        (output_channels == SPA_PCM_5_1_CHANNELS ||
         output_channels == SPA_PCM_5_1_2_CHANNELS) &&
        sample_rate == 48000u)
        return SPA_DECODED_PCM_ACTION_STEREO_UPMIX;
    if (kind == SPA_DECODED_PCM_APAC_5_1 &&
        source_channels == SPA_PCM_5_1_CHANNELS &&
        output_channels >= SPA_PCM_5_1_CHANNELS)
        return SPA_DECODED_PCM_ACTION_REORDER_5_1;
    return SPA_DECODED_PCM_ACTION_GENERIC;
}

size_t spa_reorder_5_1_decoder_to_declared_s16(const int16_t *input, size_t frames,
                                               int16_t *output)
{
    /* decoder C L R Ls Rs LFE  ->  declared L R C LFE Ls Rs */
    static const int kFromDeclared[SPA_PCM_5_1_CHANNELS] = { 1, 2, 0, 5, 3, 4 };
    size_t frame;

    if (!input || !output) return 0;

    for (frame = 0; frame < frames; frame++) {
        const int16_t *src = input + frame * SPA_PCM_5_1_CHANNELS;
        int16_t *dst = output + frame * SPA_PCM_5_1_CHANNELS;
        int16_t tmp[SPA_PCM_5_1_CHANNELS];
        int ch;

        for (ch = 0; ch < SPA_PCM_5_1_CHANNELS; ch++)
            tmp[ch] = src[kFromDeclared[ch]];
        for (ch = 0; ch < SPA_PCM_5_1_CHANNELS; ch++)
            dst[ch] = tmp[ch];
    }

    return frames * SPA_PCM_5_1_CHANNELS;
}

size_t spa_downmix_5_1_2_s16(const int16_t *input, size_t frames, int16_t *output)
{
    size_t frame;

    if (!input || !output) return 0;

    for (frame = 0; frame < frames; frame++) {
        const int16_t *src = input + frame * SPA_PCM_5_1_2_CHANNELS;
        int16_t *dst = output + frame * SPA_PCM_5_1_CHANNELS;
        const int32_t left = src[0];
        const int32_t right = src[1];
        const int32_t center = src[2];
        const int32_t lfe = src[3];
        const int32_t surroundLeft = src[4];
        const int32_t surroundRight = src[5];
        const int32_t heightLeft = src[6];
        const int32_t heightRight = src[7];

        dst[0] = (int16_t)left;
        dst[1] = (int16_t)right;
        dst[2] = (int16_t)center;
        dst[3] = (int16_t)(lfe / 2);
        dst[4] = spa_saturate_s16(surroundLeft + heightLeft / 2);
        dst[5] = spa_saturate_s16(surroundRight + heightRight / 2);
    }

    return frames * SPA_PCM_5_1_CHANNELS;
}

size_t spa_drop_5_1_2_s16(const int16_t *input, size_t frames, int16_t *output)
{
    size_t frame;

    if (!input || !output) return 0;
    for (frame = 0; frame < frames; frame++) {
        const int16_t *src = input + frame * SPA_PCM_5_1_2_CHANNELS;
        int16_t *dst = output + frame * SPA_PCM_5_1_CHANNELS;
        int ch;

        for (ch = 0; ch < SPA_PCM_5_1_CHANNELS; ch++)
            dst[ch] = src[ch];
    }
    return frames * SPA_PCM_5_1_CHANNELS;
}

size_t spa_reorder_5_1_decoder_to_declared_f32(const float *input, size_t frames,
                                               float *output)
{
    static const int kFromDeclared[SPA_PCM_5_1_CHANNELS] = { 1, 2, 0, 5, 3, 4 };
    size_t frame;

    if (!input || !output) return 0;

    for (frame = 0; frame < frames; frame++) {
        const float *src = input + frame * SPA_PCM_5_1_CHANNELS;
        float *dst = output + frame * SPA_PCM_5_1_CHANNELS;
        float tmp[SPA_PCM_5_1_CHANNELS];
        int ch;

        for (ch = 0; ch < SPA_PCM_5_1_CHANNELS; ch++)
            tmp[ch] = src[kFromDeclared[ch]];
        for (ch = 0; ch < SPA_PCM_5_1_CHANNELS; ch++)
            dst[ch] = tmp[ch];
    }

    return frames * SPA_PCM_5_1_CHANNELS;
}

size_t spa_downmix_5_1_2_f32(const float *input, size_t frames, float *output)
{
    size_t frame;

    if (!input || !output) return 0;

    for (frame = 0; frame < frames; frame++) {
        const float *src = input + frame * SPA_PCM_5_1_2_CHANNELS;
        float *dst = output + frame * SPA_PCM_5_1_CHANNELS;
        const float left = src[0];
        const float right = src[1];
        const float center = src[2];
        const float lfe = src[3];
        const float surroundLeft = src[4];
        const float surroundRight = src[5];
        const float heightLeft = src[6];
        const float heightRight = src[7];

        dst[0] = left;
        dst[1] = right;
        dst[2] = center;
        dst[3] = lfe * 0.5f;
        dst[4] = surroundLeft + heightLeft * 0.5f;
        dst[5] = surroundRight + heightRight * 0.5f;
    }

    return frames * SPA_PCM_5_1_CHANNELS;
}

size_t spa_drop_5_1_2_f32(const float *input, size_t frames, float *output)
{
    size_t frame;

    if (!input || !output) return 0;
    for (frame = 0; frame < frames; frame++) {
        const float *src = input + frame * SPA_PCM_5_1_2_CHANNELS;
        float *dst = output + frame * SPA_PCM_5_1_CHANNELS;
        int ch;

        for (ch = 0; ch < SPA_PCM_5_1_CHANNELS; ch++)
            dst[ch] = src[ch];
    }
    return frames * SPA_PCM_5_1_CHANNELS;
}

/* 4th-order Linkwitz-Riley (two cascaded 2nd-order Butterworth Q=1/sqrt(2))
 * low-pass at fc = 450 Hz, fs = 48000 Hz:
 *   0.0 dB @ 40..150 Hz, -0.8 dB @ 250 Hz, -6.0 dB @ 450 Hz,
 *  -8.0 dB @ 500 Hz, -28.1 dB @ 1000 Hz, -42.0 dB @ 1500 Hz, -52.0 dB @ 2000 Hz. */
static const double SPA_HBM_B0 =  0.00083253805952620413;
static const double SPA_HBM_B1 =  0.0016650761190524083;
static const double SPA_HBM_B2 =  0.00083253805952620413;
static const double SPA_HBM_A1 = -1.9167412231576224;
static const double SPA_HBM_A2 =  0.92007137539572725;

void spa_height_bass_mgmt_reset(spa_height_bass_mgmt_state_t *state)
{
    if (!state) return;
    memset(state, 0, sizeof(*state));
}

size_t spa_height_bass_mgmt_5_1_2_f32(spa_height_bass_mgmt_state_t *state,
                                      float *samples, size_t frames)
{
    size_t frame;

    if (!state || !samples) return 0;
    for (frame = 0; frame < frames; frame++) {
        float *f = samples + frame * SPA_PCM_5_1_2_CHANNELS;
        int side;

        for (side = 0; side < 2; side++) {
            float raw = f[6 + side];
            double x = isfinite(raw) ? (double)raw : 0.0;
            int st;

            for (st = 0; st < 2; st++) {
                double y = SPA_HBM_B0 * x + state->z1[side][st];
                state->z1[side][st] = SPA_HBM_B1 * x - SPA_HBM_A1 * y + state->z2[side][st];
                state->z2[side][st] = SPA_HBM_B2 * x - SPA_HBM_A2 * y;
                x = y;
            }
            if (isfinite(f[side]))
                f[side] += (float)x;
        }
    }
    return frames * SPA_PCM_5_1_2_CHANNELS;
}
