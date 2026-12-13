/*
 * Deterministic PCM helpers for the CarPlay type-103 render path.
 *
 * Channel order is NOT self-evident on this path; two different orders are in
 * play and they were both measured, not assumed.
 *
 * 1. The order CarPlay DECLARES.  Pioneer's AirPlayAudioFormatIndexToASBD maps
 *    format index 65 to CoreAudio layout tag 0x00790006 and index 66 to
 *    0x00c20008.  Resolved against CoreAudio itself
 *    (kAudioFormatProperty_ChannelLayoutForTag) these are:
 *      index 65 -> L R C LFE Ls Rs                    (MPEG_5_1_A)
 *      index 66 -> L R C LFE Ls Rs LeftTopFront RightTopFront
 *    The fold below is written for exactly this order.
 *
 * 2. The order the DECODER hands back.  Apple's APAC decoder, driven through
 *    AudioConverter with the raw 33-byte CarPlay magic cookie and no output
 *    layout set, emits the six channels as
 *      C L R Ls Rs LFE
 *    Measured on 74.6 s of live iOS 27 index-65 traffic
 *    (captures/apac_5_1_live_20260831_0205): channel 5 carries 100 % of its
 *    energy below 120 Hz, channels 1/2 correlate at 0.61 and channels 3/4 at
 *    0.22.  The declared order would put LFE in channel 3, which measures 1 %
 *    sub-120 Hz and cannot be an LFE feed.  A locally encoded APAC round trip
 *    confirms the decoder preserves encoder slot order rather than re-ordering
 *    to the layout tag, so this is a property of the stream, not of the oracle.
 *
 * 3. The order the STREAM ITSELF declares.  Parsing the live 33-byte cookie's
 *    apac::GlobalConfig gives channel layout tag 0x007c0006, which CoreAudio
 *    resolves as C L R Ls Rs LFE.  That is the same order the decoder was
 *    measured to emit, arrived at independently: from the bitstream rather than
 *    from the audio.  Where it disagrees with Pioneer's format-index table
 *    (which maps index 65 to 0x00790006, L R C LFE Ls Rs), the cookie wins -
 *    it is what the sender actually encoded.
 *
 * So a decoder frame must be normalised into the declared order before it is
 * folded.  spa_reorder_5_1_decoder_to_declared_s16() does that for 5.1.
 *
 * UNVERIFIED: the equivalent native order for index 66 (eight channels).  Only
 * the six-channel case has been measured.  Do not assume the eight-channel
 * stream is "the same plus two heights" until an index-66 capture is measured
 * the same way.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
#ifndef SPATIAL_DOWNMIX_H
#define SPATIAL_DOWNMIX_H

#include <stddef.h>
#include <stdint.h>

enum {
    SPA_PCM_5_1_CHANNELS = 6,
    SPA_PCM_5_1_2_CHANNELS = 8,
    SPA_APAC_5_1_LAYOUT_TAG = 0x007c0006,
    SPA_APAC_5_1_2_LAYOUT_TAG = 0x00c20008
};

/* The negotiated SETUP index is not a per-track discriminator: iOS changes
 * between AAC stereo and APAC spatial content inside one type-103 session and
 * the successful magic-cookie decoder is the source of truth. */
enum spa_decoded_pcm_kind {
    SPA_DECODED_PCM_OTHER = 0,
    SPA_DECODED_PCM_STEREO,
    SPA_DECODED_PCM_APAC_5_1,
    SPA_DECODED_PCM_APAC_5_1_2
};

enum spa_decoded_pcm_action {
    SPA_DECODED_PCM_ACTION_GENERIC = 0,
    SPA_DECODED_PCM_ACTION_STEREO_UPMIX,
    SPA_DECODED_PCM_ACTION_REORDER_5_1
};

enum spa_decoded_pcm_kind spa_classify_decoded_pcm(int codec_is_apac,
                                                    uint32_t channels,
                                                    uint32_t sample_rate,
                                                    uint32_t channel_layout_tag);
enum spa_decoded_pcm_action spa_select_decoded_pcm_action(
    enum spa_decoded_pcm_kind kind, uint32_t source_channels,
    uint32_t output_channels, uint32_t sample_rate);

/* Permute interleaved S16/F32 5.1 from the decoder's native order
 * (C L R Ls Rs LFE) into the declared CarPlay order (L R C LFE Ls Rs).
 *
 * Returns the number of output samples (frames * 6).  Exact in-place use
 * (input == output) is supported; other overlapping ranges are not.
 */
size_t spa_reorder_5_1_decoder_to_declared_s16(const int16_t *input, size_t frames,
                                               int16_t *output);
size_t spa_reorder_5_1_decoder_to_declared_f32(const float *input, size_t frames,
                                               float *output);

/* Fold interleaved S16/F32 5.1.2 into interleaved 5.1.  Input must already
 * be in the declared order documented above.
 *
 * Matrix recovered from Pioneer's SpatialAudioDownMixer path:
 *   L/R/C stay unchanged; LFE is -6 dB; each height channel is folded into
 *   its matching surround at -6 dB.  The S16 path saturates mixed surrounds to
 *   full scale; the F32 path preserves headroom for downstream SoundCheck and
 *   peak limiting.
 *
 * Returns the number of output samples (frames * 6).  Exact in-place use
 * (input == output) is supported; other overlapping ranges are not.
 */
size_t spa_downmix_5_1_2_s16(const int16_t *input, size_t frames, int16_t *output);
size_t spa_downmix_5_1_2_f32(const float *input, size_t frames, float *output);

/* Test/reference policy that deliberately discards the two height channels.
 * Input and output orders are the same as spa_downmix_5_1_2_s16(). */
size_t spa_drop_5_1_2_s16(const int16_t *input, size_t frames, int16_t *output);
size_t spa_drop_5_1_2_f32(const float *input, size_t frames, float *output);

/* Small-height bass management for native 8-channel 5.1.2 passthrough on the
 * upgraded J525 amplifier (external_512 / clear_512 only):
 *   J525's elevated drivers have hardware digital HP crossovers (R276/R277 dash
 *   mid HP 500 Hz, R220/R221 upper A-pillar tweeter HP 870 Hz) and our SHARC
 *   hook zeroes ports 36/37 before the 8x8 matrix.  Without bass management,
 *   all < 500 Hz content in Atmos TopL/TopR is lost.
 *
 *   A 4th-order Linkwitz-Riley (LR4, 450 Hz @ 48 kHz, -24 dB/oct) low-pass in
 *   double precision folds < 450 Hz of TopL/TopR into front L/R (which in turn
 *   feed door woofers R21/R23 and subwoofer R211 via stock Bus_LFE), while
 *   keeping > 1 kHz ceiling localization isolated (> 28 dB @ 1 kHz, > 42 dB @
 *   1.5 kHz) and leaving TopL/TopR itself untouched.  Headroom > 0 dBFS is
 *   preserved in float32 for downstream SoundCheck and the linked rail guard.
 */
typedef struct {
    double z1[2][2]; /* [0=TopL, 1=TopR][biquad stage 0..1] */
    double z2[2][2];
} spa_height_bass_mgmt_state_t;

void spa_height_bass_mgmt_reset(spa_height_bass_mgmt_state_t *state);
size_t spa_height_bass_mgmt_5_1_2_f32(spa_height_bass_mgmt_state_t *state,
                                      float *samples, size_t frames);

#endif /* SPATIAL_DOWNMIX_H */
