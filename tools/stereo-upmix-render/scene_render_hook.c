/*
 * scene_render_hook.c — the SCENE backend of hook/audio/stereo_upmix.c on a
 * stereo WAV, through spa_stereo_upmix_process_s16() in 768-frame calls (one
 * QSA period), so the hook path can be compared with scene_upmix.py
 * (port/test_hook_render.py).  48 kHz / 16-bit / stereo in, 6-ch 16-bit out
 * (L R C LFE Ls Rs); the output lags the input by SPA_SCENE_LATENCY_FRAMES
 * (1024) and the last 1024 engine frames are never flushed, exactly as in
 * the hook.
 *
 * Build (host, no FMA like the unit; the run_tests.sh line plus the scene files):
 *   cc -std=gnu99 -O2 -ffp-contract=off -Wall -Wextra -Werror -Ihook -Ihook/audio \
 *      tools/stereo-upmix-render/scene_render_hook.c hook/audio/stereo_upmix.c \
 *      hook/audio/soundcheck.c \
 *      hook/audio/scene_engine_math.c hook/audio/scene_clusters.c hook/audio/scene_engine.c \
 *      hook/audio/scene_mask.c hook/audio/scene_voc.c \
 *      -lm -lpthread -o build/scene_port/scene_render_hook
 *
 * Usage: scene_render_hook [--vehicle on] [--level off|normal|intense]
 *        [--mode scene|off] [--lfe off|assist] [--block 1..1024]
 *        [--alpha A] [--inst-alpha A] [--inst-gamma G] [--duck-depth D]
 *        [--rear-delay-ms MS] [--sigma-min S] [--side-lp-hz HZ] [--bleed-cancel K] [--front-keep-db DB]
 *        [--centre F] [--dynamics F] [--rear-floor-db DB] [--front-side-keep F] [--place-commit F]
 *        [--gate 0|1] [--lookahead 0..8] [--mask-blob masknet.bin] [--mask-rows rows.f32] [--guard-trace out.f32]
 *        [--gate-trace out.f32] [--vocal-attack 0..300] [--mask-worker 1]
 *        in.wav out.wav
 *
 * --guard-trace appends one float32 record [linked, rears-alone, centre-spill,
 * tx_scale, centre_scale, bus2-held, last-bind-bus] per process call (the held
 * state carried into the next call, sampled every `--block` frames): the cabin
 * guard's reductions and the trims' caller-set scales, read from
 * state._runtime after the call.  bus2-held is what centre bus 2 itself still
 * asked of the linked events (its own required reduction after the spill),
 * released but never applied (it feeds the centre trim); last-bind-bus is the
 * bus that bound the last linked event in the call (0-7, 8 = a channel rail,
 * 9 = the sub, -1 = none).  It is what upmix_dynamics.py turns into duty
 * cycle, depth, per-bus attribution and modulation rate.
 *
 * --gate 0 turns the centre move's section gate off (A/B against the tree before
 * the GUITAR round); --gate-trace writes the gate's own trace (above).
 *
 * Without --vehicle on this is the bare algorithm (what scene_upmix.py is compared with), not
 * what the car plays: --vehicle on applies spa_stereo_upmix_config_set_vehicle_scene() and the
 * LFE assist as the hook does, and --level picks the MMI level (default normal).  Options are
 * applied in order, so a later one overrides.  The status line prints the tuning the engine ran
 * (the level's), not the configured NORMAL.
 *
 * --mask-blob installs the fine mask net (scene_mask.h, the SMSKNET1 file of
 * port/export_masknet_weights.py) as AUDIO_SCENE_MASK_BLOB does on the unit.
 * --mask-rows (a -DSPA_STEREO_UPMIX_TESTING build) writes the rows the backend
 * installed, one record of 257 elig + 257 prot float32 per 512-frame control
 * boundary (zeros while the net primes), and checks the cadence (boundaries at
 * 256, 768, 1280, ... pushed frames): record r-1 is scene_upmix.py's row r.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
#include "stereo_upmix.h"
#include "scene_mask_worker.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t rd32(const uint8_t *b)
{
    return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

static uint16_t rd16(const uint8_t *b) { return (uint16_t)(b[0] | b[1] << 8); }

static void wr32(uint8_t *b, uint32_t v)
{
    b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); b[2] = (uint8_t)(v >> 16); b[3] = (uint8_t)(v >> 24);
}

static void wr16(uint8_t *b, uint16_t v) { b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); }

/* RIFF walk to the data chunk of a 48 kHz / 16-bit / stereo PCM file (plain or
 * extensible fmt); leaves the stream at the first sample, returns the frame count. */
static long open_stereo_wav(FILE *f)
{
    uint8_t h[12], c[8], fmt[40];
    int have_fmt = 0;

    if (fread(h, 1, 12, f) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) {
        fprintf(stderr, "error: not a RIFF/WAVE file\n");
        return -1;
    }
    while (fread(c, 1, 8, f) == 8) {
        uint32_t size = rd32(c + 4);
        if (!memcmp(c, "fmt ", 4)) {
            size_t n = size < sizeof fmt ? size : sizeof fmt;
            if (fread(fmt, 1, n, f) != n) break;
            if (fseek(f, (long)(size - n) + (long)(size & 1u), SEEK_CUR)) break;
            if ((rd16(fmt) != 1 && rd16(fmt) != 0xfffe) || rd16(fmt + 2) != 2 ||
                rd32(fmt + 4) != 48000 || rd16(fmt + 14) != 16) {
                fprintf(stderr, "error: input must be 48 kHz, 16-bit, stereo PCM\n");
                return -1;
            }
            have_fmt = 1;
        } else if (!memcmp(c, "data", 4)) {
            if (!have_fmt) { fprintf(stderr, "error: data before fmt\n"); return -1; }
            return (long)(size / 4u);
        } else if (fseek(f, (long)size + (long)(size & 1u), SEEK_CUR)) {
            break;
        }
    }
    fprintf(stderr, "error: WAV is missing its fmt or data chunk\n");
    return -1;
}

/* Plain WAVE_FORMAT_PCM header, 6 or 8 channels (6ch matches scene_upmix.write_wav6). */
static int write_wav_header(FILE *f, uint32_t frames, uint16_t channels)
{
    uint8_t h[44];
    const uint16_t align = (uint16_t)(channels * 2u);
    const uint32_t bytes = frames * (uint32_t)align;

    memcpy(h, "RIFF", 4); wr32(h + 4, bytes + 36u); memcpy(h + 8, "WAVEfmt ", 8);
    wr32(h + 16, 16); wr16(h + 20, 1); wr16(h + 22, channels); wr32(h + 24, 48000);
    wr32(h + 28, 48000u * (uint32_t)align); wr16(h + 32, align); wr16(h + 34, 16);
    memcpy(h + 36, "data", 4); wr32(h + 40, bytes);
    return fwrite(h, 1, sizeof h, f) == sizeof h;
}

#ifdef SPA_STEREO_UPMIX_TESTING
static FILE *rows_file;
static uint64_t rows_expected_pushed = SPA_SCENE_MASK_PREFILL_FRAMES, rows_written;
static int rows_cadence_ok = 1;

static void observe_rows(uint64_t pushed, const float *elig, const float *prot)
{
    static const float zeros[SMASK_BINS];

    if (pushed != rows_expected_pushed) rows_cadence_ok = 0;
    rows_expected_pushed = pushed + SCENE_MASK_HOP;
    if (!rows_file) return;
    if (fwrite(elig ? elig : zeros, sizeof(float), SMASK_BINS, rows_file) != SMASK_BINS ||
        fwrite(prot ? prot : zeros, sizeof(float), SMASK_BINS, rows_file) != SMASK_BINS) {
        fprintf(stderr, "error: cannot write the mask rows\n");
        exit(1);
    }
    rows_written++;
}
#endif

static FILE *trace_file;    /* --guard-trace: float32 [linked, rears, spill, tx_scale, centre_scale, bus2, bus] per call */
static FILE *gate_trace_file;

/* Deterministic offline worker: compute on submit; receive is still one
 * boundary later, exactly the minimum production-mailbox delay. No thread,
 * sleeps or scheduling assumptions; useful for onset/alignment measurements. */
static int offline_worker_submit(void *context, uint32_t generation,
                                  uint32_t sequence, const float *input)
{
    struct spa_scene_mask_worker *worker = context;
    const int accepted = worker->provider.submit(context, generation, sequence, input);
    if (accepted) (void)spa_scene_mask_worker_step(worker);
    return accepted;
}
/* --gate-trace: float32 [gate_g, gate_state, e_dif, e_sum] per process call: the centre
 * move's section gate (scene_engine.c centre_vocal) read from state._runtime._scene after
 * the call.  gate_g 1 = the full move, 0 = held phantom for the section; e_dif/e_sum are
 * the smoothed voc-minus-other contrast and ownership sum the latch decides on. */

static int parse_float(const char *text, float *value)
{
    char *end = 0;
    double v;

    errno = 0;
    v = strtod(text, &end);
    if (errno || end == text || *end || v != v) return 0;
    *value = (float)v;
    return 1;
}

int main(int argc, char **argv)
{
    static struct spa_stereo_upmix state;          /* 700 KB: never on the stack */
    static uint8_t in_bytes[SPA_STEREO_UPMIX_MAX_FRAMES * 4];
    static uint8_t out_bytes[SPA_STEREO_UPMIX_MAX_FRAMES * 16];
    static int16_t pcm2[SPA_STEREO_UPMIX_MAX_FRAMES * 2];
    static int16_t pcm_out[SPA_STEREO_UPMIX_MAX_FRAMES * 8];
    static struct scene_mask_weights blob;
    struct spa_stereo_upmix_config config;
    const char *blob_path = NULL;
    const char *paths[2] = { NULL, NULL };
    FILE *in = NULL, *out = NULL;
    long total, done = 0, block = 768;
    int i, n_paths = 0, status, vehicle = 0;
    float vocal_attack_ms = -1.0f;
    int mask_worker = 0;
    int height_enabled = -1;
    int early_gate = -1;
    int trunk_h = -1;
    static struct spa_scene_mask_worker worker;
    static struct spa_scene_mask_provider worker_provider;

    spa_stereo_upmix_default_config(&config);
    config.backend = SPA_STEREO_UPMIX_SCENE;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        float x = 0.0f;

        if (a[0] != '-' || !a[1]) {
            if (n_paths < 2) paths[n_paths++] = a; else goto usage;
            continue;
        }
        if (!v) goto usage;
        i++;
        if (!strcmp(a, "--mode")) {
            if (!strcmp(v, "scene")) config.backend = SPA_STEREO_UPMIX_SCENE;
            else if (!strcmp(v, "off")) config.backend = SPA_STEREO_UPMIX_OFF;
            else goto usage;
        } else if (!strcmp(a, "--vehicle")) {
            if (strcmp(v, "on")) goto usage;
            spa_stereo_upmix_config_set_vehicle_scene(&config);
            spa_stereo_upmix_config_set_lfe(&config, 1);        /* the hook's default (stereoLfeAssist) */
            vehicle = 1;
        } else if (!strcmp(a, "--level")) {
            if (!strcmp(v, "off")) config.level = SPA_UPMIX_LEVEL_OFF;
            else if (!strcmp(v, "normal")) config.level = SPA_UPMIX_LEVEL_NORMAL;
            else if (!strcmp(v, "intense")) config.level = SPA_UPMIX_LEVEL_INTENSE;
            else goto usage;
        } else if (!strcmp(a, "--profile")) {
            if (!strcmp(v, "stock_51")) spa_stereo_upmix_config_set_profile(&config, SPA_UPMIX_PROFILE_STOCK_51);
            else if (!strcmp(v, "clear_512")) spa_stereo_upmix_config_set_profile(&config, SPA_UPMIX_PROFILE_CLEAR_512);
            else goto usage;
        } else if (!strcmp(a, "--channels")) {
            if (!strcmp(v, "6")) spa_stereo_upmix_config_set_output_channels(&config, 6u);
            else if (!strcmp(v, "8")) spa_stereo_upmix_config_set_output_channels(&config, 8u);
            else goto usage;
        } else if (!strcmp(a, "--height")) {
            if (!strcmp(v, "0")) height_enabled = 0;
            else if (!strcmp(v, "1")) height_enabled = 1;
            else goto usage;
        } else if (!strcmp(a, "--lfe")) {
            if (!strcmp(v, "assist")) spa_stereo_upmix_config_set_lfe(&config, 1);
            else if (!strcmp(v, "off")) spa_stereo_upmix_config_set_lfe(&config, 0);
            else goto usage;
        } else if (!strcmp(a, "--block")) {
            block = strtol(v, NULL, 10);
            if (block < 1 || block > SPA_STEREO_UPMIX_MAX_FRAMES) goto usage;
        } else if (!strcmp(a, "--mask-blob")) {
            unsigned char hdr[36];
            FILE *f = fopen(v, "rb");
            size_t got = 0;
            int extra = EOF, embedded = 0;

            if (f) {
                if (fread(hdr, 1, sizeof hdr, f) == sizeof hdr &&
                    (memcmp(hdr, SVOC_MAGIC, 8) == 0 || memcmp(hdr, SVOC2_MAGIC, 8) == 0)) {
                    embedded = 1;
                    got = fread(&blob, 1, sizeof blob, f);
                } else {
                    rewind(f);
                    got = fread(&blob, 1, sizeof blob, f);
                    extra = fgetc(f);
                }
                fclose(f);
            }
            spa_stereo_upmix_config_set_scene_mask_blob(&config, &blob, got);
            if (!f || (!embedded && extra != EOF) || !config.scene_mask_blob) {
                fprintf(stderr, "error: %s is not a %u-byte %s mask blob or SCNSPLT1/SCNSPLT2 carrier\n", v, (unsigned)sizeof blob, SMASK_MAGIC);
                return 1;
            }
            blob_path = v;
        } else if (!strcmp(a, "--voc-blob")) {               /* the vocal net (scene_voc.h, SCNSPLT1/SCNSPLT2): one shared trunk and vocal tail */
            static struct scene_voc vocnet;
            static unsigned char vblob[SVOC_BLOB_BYTES + 1] SMASK_ALIGN16;
            FILE *f = fopen(v, "rb");
            size_t got = f ? fread(vblob, 1, sizeof vblob, f) : 0;

            if (f) fclose(f);
            if (scene_voc_init(&vocnet, vblob, got) != 0) {
                fprintf(stderr, "error: %s is not a valid SCNSPLT1/SCNSPLT2 blob of this build's widths\n", v);
                return 1;
            }
            blob_path = v;
            spa_stereo_upmix_config_set_scene_voc(&config, &vocnet);
        } else if (!strcmp(a, "--voc-one-shot")) {            /* after --voc-blob: the vocal net's run in one control (scene_voc.h) */
            if (!config.scene_voc || strcmp(v, "1")) goto usage;
            scene_voc_set_one_shot(config.scene_voc, 1);
        } else if (!strcmp(a, "--mask-rows")) {
#ifdef SPA_STEREO_UPMIX_TESTING
            rows_file = fopen(v, "wb");
            if (!rows_file) { fprintf(stderr, "error: cannot create %s: %s\n", v, strerror(errno)); return 1; }
            spa_stereo_upmix_test_scene_mask_observer = observe_rows;
#else
            fprintf(stderr, "error: --mask-rows needs a -DSPA_STEREO_UPMIX_TESTING build\n");
            return 2;
#endif
        } else if (!strcmp(a, "--guard-trace")) {
            trace_file = fopen(v, "wb");
            if (!trace_file) { fprintf(stderr, "error: cannot create %s: %s\n", v, strerror(errno)); return 1; }
        } else if (!strcmp(a, "--gate-trace")) {
            gate_trace_file = fopen(v, "wb");
            if (!gate_trace_file) { fprintf(stderr, "error: cannot create %s: %s\n", v, strerror(errno)); return 1; }
        } else if (!parse_float(v, &x)) {
            goto usage;
        } else if (!strcmp(a, "--alpha")) {
            spa_stereo_upmix_config_set_scene_alpha(&config, x);
        } else if (!strcmp(a, "--inst-alpha")) {
            spa_stereo_upmix_config_set_scene_inst_alpha(&config, x);
        } else if (!strcmp(a, "--inst-gamma")) {
            spa_stereo_upmix_config_set_scene_inst_gamma(&config, x);
        } else if (!strcmp(a, "--duck-depth")) {
            spa_stereo_upmix_config_set_scene_duck_depth(&config, x);
        } else if (!strcmp(a, "--rear-delay-ms")) {
            spa_stereo_upmix_config_set_scene_rear_delay_ms(&config, x);
        } else if (!strcmp(a, "--sigma-min")) {
            spa_stereo_upmix_config_set_scene_sigma_min(&config, x);
        } else if (!strcmp(a, "--side-lp-hz")) {
            spa_stereo_upmix_config_set_scene_side_lp_hz(&config, x);
        } else if (!strcmp(a, "--bleed-cancel")) {
            spa_stereo_upmix_config_set_scene_bleed_cancel(&config, x);
        } else if (!strcmp(a, "--front-keep-db")) {
            spa_stereo_upmix_config_set_scene_front_keep_db(&config, x);
        } else if (!strcmp(a, "--centre")) {
            spa_stereo_upmix_config_set_scene_centre(&config, x);
        } else if (!strcmp(a, "--dynamics")) {
            spa_stereo_upmix_config_set_scene_dynamics(&config, x);
        } else if (!strcmp(a, "--rear-floor-db")) {
            spa_stereo_upmix_config_set_scene_rear_floor_db(&config, x);
        } else if (!strcmp(a, "--front-side-keep")) {
            spa_stereo_upmix_config_set_scene_front_side_keep(&config, x);
        } else if (!strcmp(a, "--place-commit")) {
            spa_stereo_upmix_config_set_scene_place_commit(&config, x);
        } else if (!strcmp(a, "--gate")) {
            spa_stereo_upmix_config_set_scene_centre_gate(&config, x);
        } else if (!strcmp(a, "--lookahead")) {              /* controls of mask look-ahead (stereo_upmix.h scene_lookahead) */
            if (!isfinite(x) || x < 0.0f || x > SPA_SCENE_LOOKAHEAD_MAX || floorf(x) != x) goto usage;
            spa_stereo_upmix_config_set_scene_lookahead(&config, (uint32_t)x);
        } else if (!strcmp(a, "--vocal-attack")) {
            if (!isfinite(x) || x < 0.0f || x > 300.0f) goto usage;
            vocal_attack_ms = x;
        } else if (!strcmp(a, "--mask-worker")) {
            if (x != 1.0f) goto usage;
            mask_worker = 1;
        } else if (!strcmp(a, "--early-gate")) {
            if (x != 0.0f && x != 1.0f) goto usage;
            early_gate = (int)x;
        } else if (!strcmp(a, "--trunk-h")) {
            if (x != 0.0f && x != 1.0f) goto usage;
            trunk_h = (int)x;
        } else {
            goto usage;
        }
    }
    if (n_paths != 2) goto usage;
    if (config.backend == SPA_STEREO_UPMIX_OFF) {      /* the exact bypass, as audio_hook.c arms it */
        spa_stereo_upmix_config_set_lfe(&config, 0);
        config.front_gain_q15 = 32768u;
    }

    in = fopen(paths[0], "rb");
    if (!in) { fprintf(stderr, "error: cannot open %s: %s\n", paths[0], strerror(errno)); return 1; }
    total = open_stereo_wav(in);
    if (total < 0) return 1;
    if (mask_worker) {
        if (spa_scene_mask_worker_start_voc(&worker, config.scene_mask_blob, config.scene_voc,
                1u, SPA_SCENE_MASK_WORKER_NO_THREAD)) {
            fprintf(stderr, "error: --mask-worker requires a valid mask or split blob\n"); return 1;
        }
        worker_provider = worker.provider;
        worker_provider.submit = offline_worker_submit;
        spa_stereo_upmix_config_set_scene_mask_provider(&config, &worker_provider);
        config.scene_mask_blob = NULL;
    }
    status = spa_stereo_upmix_init(&state, &config);
    if (status == SPA_STEREO_UPMIX_OK && vocal_attack_ms >= 0.0f)
        scene_engine_set_vocal_attack_ms(&state._runtime._scene, vocal_attack_ms);
    if (status == SPA_STEREO_UPMIX_OK && height_enabled >= 0)
        spa_stereo_upmix_set_height_enabled(&state, height_enabled);
    if (status == SPA_STEREO_UPMIX_OK && early_gate >= 0)
        state._runtime._scene.early_gate_on = early_gate;
    if (status == SPA_STEREO_UPMIX_OK && trunk_h >= 0)
        state._runtime._scene.height_use_trunk_voc = trunk_h;
    if (status != SPA_STEREO_UPMIX_OK) {
        fprintf(stderr, "error: upmixer initialisation failed (%d)\n", status);
        return 1;
    }
    const uint16_t out_ch = (uint16_t)state.config.output_channels;
    out = fopen(paths[1], "wb");
    if (!out || !write_wav_header(out, (uint32_t)total, out_ch)) {
        fprintf(stderr, "error: cannot create %s: %s\n", paths[1], strerror(errno));
        return 1;
    }
    while (done < total) {
        size_t frames = (size_t)(total - done < block ? total - done : block), s;

        if (fread(in_bytes, 4, frames, in) != frames) { fprintf(stderr, "error: WAV data truncated\n"); return 1; }
        for (s = 0; s < frames * 2; s++) pcm2[s] = (int16_t)rd16(in_bytes + 2 * s);
        status = spa_stereo_upmix_process_s16(&state, pcm2, frames, pcm_out, frames);
        if (status != SPA_STEREO_UPMIX_OK) { fprintf(stderr, "error: upmixer failed (%d)\n", status); return 1; }
        if (trace_file) {
            const float rec[7] = { state._runtime._guard_reduction[0],
                                   state._runtime._guard_reduction[1],
                                   state._runtime._guard_reduction[2],
                                   1.0f - state._runtime._tx_trim,
                                   1.0f - state._runtime._centre_trim,
                                   state._runtime._guard_reduction[3],
                                   state._runtime._guard_reduction[0] > 0.0f
                                       ? state._runtime._guard_reduction[4] : -1.0f };

            if (fwrite(rec, sizeof rec, 1, trace_file) != 1) {
                fprintf(stderr, "error: cannot write the guard trace\n");
                return 1;
            }
        }
        if (gate_trace_file) {
            const float grec[4] = { state._runtime._scene.gate_g,
                                    (float)state._runtime._scene.gate_state,
                                    state._runtime._scene.e_dif,
                                    state._runtime._scene.e_sum };

            if (fwrite(grec, sizeof grec, 1, gate_trace_file) != 1) {
                fprintf(stderr, "error: cannot write the gate trace\n");
                return 1;
            }
        }
        for (s = 0; s < frames * out_ch; s++) wr16(out_bytes + 2 * s, (uint16_t)pcm_out[s]);
        if (fwrite(out_bytes, (size_t)out_ch * 2u, frames, out) != frames) { fprintf(stderr, "error: cannot write %s\n", paths[1]); return 1; }
        done += (long)frames;
    }
    if (fclose(out)) { fprintf(stderr, "error: cannot finish %s\n", paths[1]); return 1; }
    fclose(in);
    if (trace_file && fclose(trace_file)) { fprintf(stderr, "error: cannot finish the guard trace\n"); return 1; }
    if (gate_trace_file && fclose(gate_trace_file)) { fprintf(stderr, "error: cannot finish the gate trace\n"); return 1; }
#ifdef SPA_STEREO_UPMIX_TESTING
    if (rows_file && fclose(rows_file)) { fprintf(stderr, "error: cannot finish the mask rows\n"); return 1; }
    if (!rows_cadence_ok) { fprintf(stderr, "error: mask control boundaries off the 256 + 512 r cadence\n"); return 1; }
    fprintf(stderr, "mask rows: %llu records\n", (unsigned long long)rows_written);
#endif
    fprintf(stderr, "vehicle=%s level=%s\n", vehicle ? "on" : "off",
            state.config.level == SPA_UPMIX_LEVEL_OFF ? "off" :
            state.config.level == SPA_UPMIX_LEVEL_INTENSE ? "intense" : "normal");
    fprintf(stderr, "rendered %ld frames (%.3f s) mode=%s block=%ld latency=%d frames lfe=%s mask=%s "
            "front_q15=%u alpha=%.3f inst_alpha=%.3f inst_gamma=%.3f duck_depth=%.3f "
            "rear_delay_ms=%.2f sigma_min=%.3f side_lp_hz=%.0f bleed_cancel=%.3f "
            "gate_open_slow=%u gate_open_fast=%u\n%s\n",
            total, (double)total / 48000.0,
            state.config.backend == SPA_STEREO_UPMIX_SCENE ? "scene" : "off", block,
            state.config.backend == SPA_STEREO_UPMIX_SCENE ? (int)spa_stereo_upmix_scene_latency_frames(&state.config) : 0,
            state.config.lfe_enabled ? "assist" : "off", blob_path ? blob_path : "none",
            (unsigned)state.config.front_gain_q15,
            (double)state._runtime._scene.cfg.alpha, (double)state._runtime._scene.cfg.inst_alpha,
            (double)state.config.scene.inst_gamma, (double)state._runtime._scene.cfg.duck_depth,
            (double)state.config.scene.rear_delay_ms, (double)state.config.scene.sigma_min,
            (double)state._runtime._scene.cfg.side_lp_hz, (double)state.config.scene.bleed_cancel,
            (unsigned)state._runtime._scene.gate_open_slow,
            (unsigned)state._runtime._scene.gate_open_fast, paths[1]);
    return 0;

usage:
    fprintf(stderr, "usage: %s [--vehicle on] [--level off|normal|intense] [--mode scene|off] [--lfe off|assist] [--block 1..1024] "
            "[--alpha A] [--inst-alpha A] [--inst-gamma G] [--duck-depth D] [--rear-delay-ms MS] "
            "[--sigma-min S] [--side-lp-hz HZ] [--bleed-cancel K] [--front-keep-db DB] [--centre F] [--dynamics F] "
            "[--rear-floor-db DB] [--front-side-keep F] [--place-commit F] [--gate 0|1] [--lookahead 0..8] [--mask-blob masknet.bin] [--voc-blob vocnet.bin] "
            "[--mask-rows rows.f32] [--guard-trace out.f32] [--gate-trace out.f32] [--vocal-attack 0..300] [--mask-worker 1] [--early-gate 0|1] [--trunk-h 0|1] in.wav out.wav\n", argv[0]);
    return 2;
}
