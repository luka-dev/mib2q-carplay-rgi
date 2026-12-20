/*
 * SCENE stereo upmixer for the fixed MHI2Q PCM6 rail.
 *
 * The output order is always L, R, C, LFE, Ls, Rs.  C is deliberately zero
 * because the Audi amplifier already derives its centre.  The scene renderer
 * (scene_engine.h) makes the front and the rear; its mask net's bass/drum
 * posteriors steer the phase-recovered LFE V2 assist.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
#ifndef STEREO_UPMIX_H
#define STEREO_UPMIX_H

#include <stddef.h>
#include <stdint.h>

#include "scene_engine.h"   /* before <math.h> everywhere: QNX 6.5 math.h size_t guard */
#include "scene_mask.h"
#include "scene_mask_worker.h"
#include "scene_voc.h"

enum {
    SPA_STEREO_UPMIX_INPUT_CHANNELS = 2,
    SPA_STEREO_UPMIX_OUTPUT_CHANNELS = 6,
    SPA_STEREO_UPMIX_MAX_OUTPUT_CHANNELS = 8,
    SPA_STEREO_UPMIX_MAX_FRAMES = 1024,
    SPA_STEREO_UPMIX_SAMPLE_RATE = 48000,

    /* Q15 gains.  32768 is unity and is intentionally representable here. */
    SPA_STEREO_UPMIX_FRONT_Q15_DEFAULT = 32670,
    SPA_STEREO_UPMIX_FRONT_Q15_LFE_DEFAULT = 31392,
    /* Relative assist level, NOT the whole subwoofer feed: corrected BANK1
     * also feeds its sub bus from L/R/C/Ls/Rs. 0 dB re11585 does not mean off.
     * See the LFE assist comment in stereo_upmix.c for what it does on the sub bus. */
    SPA_STEREO_UPMIX_LFE_Q15_DEFAULT = 11585,
    SPA_STEREO_UPMIX_LFE_Q15_MAX = 16384,
    /* SCENE backend: the engine emits a sample only once its 1024-sample
     * analysis frame is complete, so process_s16 primes its output FIFO with
     * this many zero frames and from then on every call emits exactly the
     * frames it was given.  Output frame i is input frame i - 1024 rendered
     * (21.3 ms; the rear pair adds scene.rear_delay_ms on top). */
    SPA_SCENE_LATENCY_FRAMES = SCENE_NFFT,
    /* FIFO bound: content before a pop is at most SCENE_HOP + frames (the
     * engine never holds more than one hop back once primed); 2048 leaves slack. */
    SPA_SCENE_FIFO_FRAMES = SPA_STEREO_UPMIX_MAX_FRAMES + SCENE_NFFT,
    /* SCENE mask cadence: the net c runtime (scene_mask.h) runs on every
     * SCENE_MASK_HOP (512) input frames, and its row must be installed after
     * 512r-256 and before 512r pushed frames to apply to frames 2r and 2r+1
     * exactly like scene_upmix.py's inst_mask[(t*hop)//512] (scene_engine.c
     * header).  So the accumulator starts half full of zeros: the net's 512-frame
     * calls end at 256, 768, 1280, ... pushed frames, each call installs its row
     * before the next frame is pushed, and the latency stays SPA_SCENE_LATENCY_FRAMES
     * (nothing is held back).  Row r (Python index) is therefore the net's call
     * r-1, which returns its control r-3 (scene_mask.h timing); rows 0..2 do
     * not exist (spatial only until then, exactly as with no net).  With a
     * scene_mask_provider (the worker, scene_mask_worker.h) the same boundary
     * submits the 512 frames and installs the newest row the worker finished:
     * the row of a boundary applies from the next one on, one control (512
     * frames, 10.7 ms) later than here, one more per control the net needs
     * beyond its period; rows the worker could not take (busy) are skipped. */
    SPA_SCENE_MASK_PREFILL_FRAMES = SCENE_MASK_HOP / 2
};

enum spa_stereo_upmix_output_channel {
    SPA_STEREO_UPMIX_CHANNEL_L = 0,
    SPA_STEREO_UPMIX_CHANNEL_R = 1,
    SPA_STEREO_UPMIX_CHANNEL_C = 2,
    SPA_STEREO_UPMIX_CHANNEL_LFE = 3,
    SPA_STEREO_UPMIX_CHANNEL_LS = 4,
    SPA_STEREO_UPMIX_CHANNEL_RS = 5,
    SPA_STEREO_UPMIX_CHANNEL_TFL = 6,
    SPA_STEREO_UPMIX_CHANNEL_TFR = 7
};

/* Amplifier matrix profile (AUDIO_UPMIX_PROFILE):
 *  - STOCK_51:  Stock J525 Bank 1 / Bose / B&O Adv with front->rear (-3 dB)
 *               and C<->L/R crosstalk (bit-exact calibrated default).
 *  - CLEAR_512: Patched J525 5.1.2 firmware (clean diagonal L/R/C/Rear matrix,
 *               hardware Bus_LFE crossover preserved, discrete TFL/TFR height). */
enum spa_upmix_profile {
    SPA_UPMIX_PROFILE_STOCK_51  = 0,
    SPA_UPMIX_PROFILE_CLEAR_512 = 1
};


/* OFF is a safety bypass, not an alternative upmix profile.  SCENE is the
 * scene renderer of scene_engine.h (docs/audio/UPMIX_SCENE_ALGORITHM_2026-10-08.md
 * §18): it needs no model beyond the optional mask blob, emits the engine's own
 * levels (L/R = the input minus the transferred objects, Ls/Rs = the engine's
 * rear, all at unity scale, as the car kit renders), lags by
 * SPA_SCENE_LATENCY_FRAMES and keeps the LFE V2 assist and the cabin guard.
 * front_gain_q15 is only the LFE assist's paired front headroom (init sets it
 * to unity when the assist is off). */
enum spa_stereo_upmix_backend {
    SPA_STEREO_UPMIX_OFF = 0,
    SPA_STEREO_UPMIX_SCENE = 1
};

/* The cabin guard (spa_upmix_cabin_guard) bounds J525 post-C4B4F speaker
 * circuits against C4ED3 thresholds, <65 Hz subwoofer excursion from the
 * low-passed L/R already in spa_upmix_lfe_normalized(), the pure Ls/Rs MOST
 * rail inside held[1], and bus-2 phantom-centre spillover. */
enum spa_stereo_upmix_status {
    SPA_STEREO_UPMIX_OK = 0,
    SPA_STEREO_UPMIX_ERROR_ARGUMENT = -1,
    SPA_STEREO_UPMIX_ERROR_CONFIG = -2,
    SPA_STEREO_UPMIX_ERROR_UNSUPPORTED = -3,
    SPA_STEREO_UPMIX_ERROR_NOT_INITIALIZED = -4,
    SPA_STEREO_UPMIX_ERROR_BLOCK_TOO_LARGE = -5,
    SPA_STEREO_UPMIX_ERROR_OUTPUT_TOO_SMALL = -6,
    SPA_STEREO_UPMIX_ERROR_STATE_OVERLAP = -7
};

struct spa_stereo_upmix_config {
    uint32_t sample_rate_hz;
    uint32_t front_gain_q15;
    uint32_t lfe_gain_q15;
    uint32_t lfe_enabled;
    enum spa_stereo_upmix_backend backend;
    /* SCENE backend: the engine's SceneConfig, variant J defaults from
     * scene_config_defaults().  The hook's AUDIO_SCENE_* knobs go through the
     * spa_stereo_upmix_config_set_scene_* setters below (clamped); init()
     * rejects n_fft/hop other than 1024/256 and out-of-range knobs. */
    struct scene_config scene;
    /* SCENE: the fine mask net's weights (scene_mask.h, 'SMSKNET1'), caller
     * owned and alive for the state's lifetime; NULL = spatial only (no mask,
     * duck off).  Set through spa_stereo_upmix_config_set_scene_mask_blob(). */
    const struct scene_mask_weights *scene_mask_blob;
    /* SCENE: the mask net on a worker (scene_mask_worker.h), caller owned and
     * started on the blob before init(); NULL = the net runs synchronously on
     * the audio thread from scene_mask_blob (tools, tests, AUDIO_SCENE_MASK_SYNC).
     * With a provider the blob is the worker's business and may be NULL here.
     * Set through spa_stereo_upmix_config_set_scene_mask_provider(). */
    const struct spa_scene_mask_provider *scene_mask_provider;
    /* SCENE: the vocal net (scene_voc.h), an initialised instance, caller owned and
     * outliving the state (not embedded). One shared-FFT net contains the frozen
     * net-c trunk and learned vocal branch; rear rows stay net c's at each control. NULL = net
     * c's own vocal row.  Read on the audio thread only without a provider (tools,
     * tests, the synchronous path); with a worker it is the worker's
     * (spa_scene_mask_worker_start_voc).  Set through
     * spa_stereo_upmix_config_set_scene_voc(). */
    struct scene_voc *scene_voc;
    /* SCENE: the starting level (enum spa_upmix_level, below), NORMAL by default;
     * spa_stereo_upmix_set_level() changes it on the running state. */
    int level;
    /* SCENE: how much of the centred lead vocal moves from L/R to C (0..1, 0 =
     * C silent); needs the mask net (the vocal posterior).  Default 1. */
    float scene_centre;
    /* SCENE: depth of the rear dynamics and of the kick accent on the LFE at
     * the INTENSE level (0..1, 0 = a static scene as before 2026-11-11);
     * NORMAL uses half of it.  The attack hold runs at that half on NORMAL
     * and not at all on INTENSE.  Default 1. */
    float scene_dynamics;
    /* SCENE, INTENSE only: time-domain delayed (12.2/15.0 ms), 2-stage Schroeder
     * all-pass-decorrelated, 220-6000 Hz band-limited rear fill from the lead-free
     * remaining front, different on Ls and Rs and yielding to the cabin guard
     * (stereo_upmix.c, spa_upmix_rear_floor).  0 = off; set via
     * AUDIO_UPMIX_REAR_FLOOR_DB / --rear-floor-db.  Default 10. */
    float scene_rear_floor_db;
    /* SCENE, INTENSE only: minimum fraction of input Side (L - R) amplitude
     * kept in the front per bin (0 = off, 0.05..0.85) so full-transfer INTENSE
     * does not collapse dashboard stereo width onto C.  Default 0.50 (-6 dB). */
    float scene_front_side_keep;
    /* SCENE, INTENSE only: off-centre placement commitment (0 = off, 0..1;
     * default 1.0).  Commits admitted off-centre places and off-centre semantic
     * instrument bins past Haas precedence while tapering centred coherent
     * instrument leakage; 0 on NORMAL (sample-exact). */
    float scene_place_commit;
    /* SCENE: the section gate on the centre move (0 = off, 0..1; default 1 = on).
     * On a guitar wall the net's "other" posterior outweighs "vocals" and all four
     * posteriors inflate (the teachers put distorted-guitar body into their vocal
     * stems); the gate then holds the centred lead phantom for the section (fade
     * 1.5 s) and gives the move back when the contrast turns vocal, so the guitars
     * stay in the door midranges.  Needs the mask rows; a blob without them (older
     * provider) leaves the gate inert.  Set via AUDIO_SCENE_CENTRE_GATE. */
    float scene_centre_gate;
    /* SCENE: look-ahead of the mask nets, in controls (512 frames, 10.7 ms), 0..SPA_SCENE_LOOKAHEAD_MAX.  The nets
     * hear the input as it arrives; everything else (engine, dry ring, LFE) hears it this many controls later.
     * A net's row describes a moment it can only judge two controls after it (its 2048-sample window) and the
     * worker hands it over one more control later; with 0 that row is applied to the sound that follows the one it
     * describes, and a voice that starts singing stays in the phantom centre until the row catches up (measured
     * 2026-11-16 with the vocal net: 30 % of the voice in C in the first 25 ms, 82 % at 100-200 ms).  The output is
     * this much later on top of SPA_SCENE_LATENCY_FRAMES at every level, OFF included: the caller must report
     * spa_stereo_upmix_scene_latency_frames() to the sender and drain as much at the end of a stream.
     * 0 = as before, sample for sample.  Set through spa_stereo_upmix_config_set_scene_lookahead(). */
    uint32_t scene_lookahead;
    /* Amplifier calibration profile (STOCK_51 default, CLEAR_512 for patched J525 5.1.2)
     * and interleaved output stride (6 for 5.1, 8 for 5.1.2 with TFL/TFR height). */
    enum spa_upmix_profile profile;
    uint32_t output_channels;
};
enum { SPA_SCENE_LOOKAHEAD_MAX = 8 };

/* Runtime details are public only so callers can embed the complete state and
 * the realtime path never has to allocate.  Callers must not inspect or alter
 * fields whose names start with an underscore. */
struct spa_upmix_biquad_coefficients {
    float b0;
    float b1;
    float b2;
    float a1;
    float a2;
};

enum {
    SPA_FLOOR_DELAY_L = 587,   /* 12.23 ms pre-delay on Ls (prime, in 11..15 ms) */
    SPA_FLOOR_DELAY_R = 719,   /* 14.98 ms pre-delay on Rs (prime, 2.75 ms offset) */
    SPA_FLOOR_AP1_L = 113,     /* 2.35 ms Schroeder all-pass 1 on Ls */
    SPA_FLOOR_AP2_L = 251,     /* 5.23 ms Schroeder all-pass 2 on Ls */
    SPA_FLOOR_AP1_R = 149,     /* 3.10 ms Schroeder all-pass 1 on Rs */
    SPA_FLOOR_AP2_R = 307      /* 6.40 ms Schroeder all-pass 2 on Rs */
};

struct spa_stereo_upmix_runtime {
    /* Two-stage L/R biquad cascade (kDoorReliefBp + kLfeLow) plus phase recovery/dynamics. */
    float _lfe_low48_state[2][3][2];   /* per channel: door relief, the two LFE sections */
    float _lfe_power_l;
    float _lfe_power_r;
    float _lfe_cross;
    float _lfe_polarity;
    float _lfe_target_polarity;
    float _lfe_fast_envelope;
    float _lfe_slow_envelope;
    float _lfe_dynamic_gain;
    float _lfe_bus_lr;           /* 65 Hz LR4 low-passed (L + R) in S16 units for TRUE sub bound */
    uint32_t _lfe_correlation_tick;
    /* Cabin guard: the gain reductions it is holding, 0 = none (so a zeroed
     * runtime is the idle guard).  See spa_upmix_cabin_guard(). */
    float _guard_reduction[6];   /* [0] linked, [1] rears alone, [2] centre->L/R spill,
                                  * [3] linked reduction attributable to centre bus 2,
                                  * [4] the bus that bound the last linked event
                                  *     (0-7; 8 = a channel rail, 9 = the sub excursion; set only with [0]),
                                  * [5] height TFL/TFR rail ceiling (clear_512 8ch only) */
    float _tx_trim;              /* rear trim: 1 - the engine's transfer scale (0 = the whole scene) */
    float _centre_trim;          /* centre trim: 1 - centre_vocal's share scale (0 = the full move to C) */
    float _centre_quiet;         /* centre trim: seconds since centre bus 2 last asked anything */
    /* Rear dynamics (spa_upmix_rear_dynamics): the three power averages, the
     * hop accumulator, the track's short and long energy with the swell they
     * give, and the smoothed rear gain (0 = not started). */
    float _dyn_p5, _dyn_p60, _dyn_p300;
    float _dyn_acc; uint32_t _dyn_acc_n, _dyn_hops;
    float _dyn_energy_short, _dyn_energy_long, _dyn_swell;
    float _dyn_gain, _dyn_onset, _dyn_tail;
    float _treble_lowpass[SPA_STEREO_UPMIX_OUTPUT_CHANNELS];
    /* Time-domain rear floor (spa_upmix_rear_floor): 220-6000 Hz biquad states
     * for (L, R, C, Ls, Rs), prime pre-delays + 2 Schroeder all-pass sections
     * per surround channel, and 100 ms power / 40-300 ms gain smoothers. */
    float _floor_bp_state[5][3][2];
    float _floor_dl_l[SPA_FLOOR_DELAY_L];
    float _floor_dl_r[SPA_FLOOR_DELAY_R];
    float _floor_ap1_l[SPA_FLOOR_AP1_L];
    float _floor_ap2_l[SPA_FLOOR_AP2_L];
    float _floor_ap1_r[SPA_FLOOR_AP1_R];
    float _floor_ap2_r[SPA_FLOOR_AP2_R];
    uint32_t _floor_pos[6];
    float _floor_pf, _floor_pr, _floor_ps, _floor_gain, _floor_onset;
    /* Dual-rate band-limited (220-6000 Hz) onset/density detector for rear floor:
     * separates isolated dry hits (deep slap-echo cut) from repeated kick/drum rolls. */
    float _floor_det_bp[2][3][2];
    float _floor_pfast, _floor_p5, _floor_p60, _floor_duty;
    uint32_t _floor_hold;
    /* Post-FIFO raised-cosine height ramp (0..960 frames = 20 ms) and per-sample
     * height dynamics smoother (clear_512 8ch click-free live toggle). */
    uint32_t _ht_ramp;
    float _ht_smooth;
    /* Deterministic bus-aware pre-held headroom controller (clear_512 only):
     * 64-bin ~1 s sliding histogram of per-256-sample-hop feasible rear peak scale r in [0,1]. */
    uint16_t _bus_r_hist[64];
    uint32_t _bus_r_count;
    uint32_t _bus_tick;
    float _bus_hop_peak;
    float _bus_tx;
    float _bus_floor_yield;
    /* SCENE backend: the engine (265 KB, so it lives here, never on a stack)
     * and its output FIFO in engine order L R C LFE Ls Rs [TFL TFR], float [-1,1]. */
    struct scene_state _scene;
    float _scene_fifo[SPA_SCENE_FIFO_FRAMES * SPA_STEREO_UPMIX_MAX_OUTPUT_CHANNELS];
    uint32_t _scene_fifo_count;
    /* the stereo input SPA_SCENE_LATENCY_FRAMES late: the bypass side of the level fade */
    float _dry_ring[SPA_SCENE_LATENCY_FRAMES * SPA_STEREO_UPMIX_INPUT_CHANNELS];
    uint32_t _dry_pos;
    /* the look-ahead delay of the input (config.scene_lookahead controls; interleaved stereo) */
    float _look_ring[SPA_SCENE_LOOKAHEAD_MAX * SCENE_MASK_HOP * SPA_STEREO_UPMIX_INPUT_CHANNELS];
    float _look_gain_ring[SPA_SCENE_LOOKAHEAD_MAX * SCENE_MASK_HOP];
    uint32_t _look_pos;
    /* SCENE mask runtime (193 KB) and its 512-frame accumulator; _scene_mask_on
     * only when a blob was configured and accepted.  The LFE V2 confidences of
     * the current control are held for its frames. */
    struct scene_mask _scene_mask;
    float _scene_mask_acc[SCENE_MASK_HOP * SPA_STEREO_UPMIX_INPUT_CHANNELS];
    uint32_t _scene_mask_fill;
    uint32_t _scene_mask_on;
    uint64_t _scene_pushed;          /* input frames pushed since arm (cadence bookkeeping) */
    float _scene_lfe_bass;
    float _scene_lfe_drum;
    /* SCENE with a provider: the row received at the last boundary, the
     * worker's generation (bumped by reset(), forwarded through the provider)
     * and the sequence of the last submitted control. */
    struct spa_scene_mask_row _scene_mask_row;
    float _scene_vocnet_row[SMASK_BINS];          /* the vocal net's row on the synchronous path */
    uint32_t _scene_mask_generation;
    uint32_t _scene_mask_sequence;
    uint32_t _scene_mask_primed_cnt;     /* saturating submitted boundary count (never wraps) */
    uint32_t _scene_mask_last_row_seq;   /* sequence of most recently accepted worker row */
    uint32_t _scene_mask_age;            /* controls elapsed without a fresh row after prime */
    uint32_t _scene_mask_busy_win;       /* 8-control bitmask of submit refusals */
    uint32_t _scene_mask_dsp_only_rem;   /* overload circuit-breaker cooldown in controls (~1 s) */
    uint32_t _scene_mask_overload_trips; /* diagnostic count of overload trips */
    /* the centre gate's working rows, copied from the accepted row (either mask
     * path) at each boundary and handed to scene_engine_set_vocal(); the engine
     * keeps its own copies, these are only the hand-over */
    float _scene_voc_other[SMASK_BINS];
    float _scene_voc_own[SMASK_BINS];
};

/* per-level tuning values that glide on a level change (spa_upmix_apply_level) */
#define SPA_UPMIX_TUNE_SLOTS 14

struct spa_stereo_upmix {
    struct spa_stereo_upmix_config config;
    uint32_t _initialized;
    struct spa_stereo_upmix_runtime _runtime;
    /* SCENE level (spa_stereo_upmix_set_level): requested by any thread, applied
     * by the audio thread at the next process call; _wet fades 0 (bypass) .. 1. */
    volatile int _level_req;
    int _level_applied;
    float _wet;
    /* the engine tuning (alpha, inst_alpha, duck_depth, side_lp_hz,
     * front_keep_db, wide_pair_alpha, surround, dynamics, attack hold) now and the level's target:
     * a change glides over SPA_UPMIX_LEVEL_FADE_MS, not a step */
    float _tune[SPA_UPMIX_TUNE_SLOTS];
    float _tune_from[SPA_UPMIX_TUNE_SLOTS];
    float _tune_target[SPA_UPMIX_TUNE_SLOTS];
    float _tune_t;                   /* 0..1 through the glide */
    volatile int _height_req;        /* 1 = synthesize TFL/TFR on clear_512 8ch (default 1), 0 = mute height */

    /* A complete 1024-frame stereo packet is staged before output starts.
     * This makes widening safe even when the PCM2 and PCM6 ranges overlap. */
    int16_t _input_scratch[SPA_STEREO_UPMIX_MAX_FRAMES *
                           SPA_STEREO_UPMIX_INPUT_CHANNELS];
    float _scene_input_scratch[SPA_STEREO_UPMIX_MAX_FRAMES *
                               SPA_STEREO_UPMIX_INPUT_CHANNELS];
    /* the block as it arrived, for the mask nets, when scene_lookahead delays the rest */
    float _scene_mask_scratch[SPA_STEREO_UPMIX_MAX_FRAMES *
                              SPA_STEREO_UPMIX_INPUT_CHANNELS];
    float _scene_gain_scratch[SPA_STEREO_UPMIX_MAX_FRAMES];
};

/* The reusable default is the exact OFF bypass with the variant J scene
 * defaults; production selects SCENE. */
void spa_stereo_upmix_default_config(struct spa_stereo_upmix_config *config);

/* SCENE upmix level, the MMI "CarPlay UpMix" choice.  OFF is the bypass ([L, R, 0, 0,
 * 0, 0], still SPA_SCENE_LATENCY_FRAMES late so the switch never jumps in time); NORMAL
 * is the configured scene; INTENSE is the full-stage high-transfer tuning, rear
 * delay always as configured.  Every change takes SPA_UPMIX_LEVEL_FADE_MS: to and from
 * OFF an ease in/out crossfade with the plain stereo, between NORMAL and INTENSE a linear
 * glide of the tuning.  A new stream (init/reset) starts at its level directly. */
enum spa_upmix_level {
    SPA_UPMIX_LEVEL_OFF = 0,
    SPA_UPMIX_LEVEL_NORMAL = 1,
    SPA_UPMIX_LEVEL_INTENSE = 2,
    SPA_UPMIX_LEVEL_COUNT = 3
};
#define SPA_UPMIX_LEVEL_FADE_MS 300
/* Safe from any thread (one int store); out of range is ignored. */
void spa_stereo_upmix_set_level(struct spa_stereo_upmix *state, int level);
/* Audio thread only. Stop synthesis on this period, retaining the dry delay. */
void spa_stereo_upmix_force_dry(struct spa_stereo_upmix *state);
/* Live toggle for clear_512 8-channel TFL/TFR height synthesis (default 1). */
void spa_stereo_upmix_set_height_enabled(struct spa_stereo_upmix *state, int enabled);

/* Front ~=0.958 with LFE V2, otherwise ~=0.997; the dynamic limiter still bounds output. */
void spa_stereo_upmix_config_set_lfe(
    struct spa_stereo_upmix_config *config, int enabled);

/* SCENE knobs (the AUDIO_SCENE_* environment), each clamped to its range:
 * alpha 0..1 (transfer fraction), inst_alpha 0..1, inst_gamma 0.1..4,
 * inst_gamma_lo 0 (off) or 0.1..4 (< 700 Hz), duck_depth 0..1,
 * rear_delay_ms -50..50 (signed: < 0 delays the front), sigma_min 0.01..1,
 * side_lp_hz 0 (off) or 1000..24000, bleed_cancel 0..0.5,
 * front_keep_db 0 (off) or 0.5..12 (the most the transfers may take from the front),
 * wide_pair 0 (off) or 0.05..1 (wide_pair_alpha for double-tracked pairs). */
void spa_stereo_upmix_config_set_scene_alpha(struct spa_stereo_upmix_config *config, float value);
void spa_stereo_upmix_config_set_scene_inst_alpha(struct spa_stereo_upmix_config *config, float value);
void spa_stereo_upmix_config_set_scene_inst_gamma(struct spa_stereo_upmix_config *config, float value);
void spa_stereo_upmix_config_set_scene_inst_gamma_lo(struct spa_stereo_upmix_config *config, float value);
void spa_stereo_upmix_config_set_scene_duck_depth(struct spa_stereo_upmix_config *config, float value);
void spa_stereo_upmix_config_set_scene_rear_delay_ms(struct spa_stereo_upmix_config *config, float value);
void spa_stereo_upmix_config_set_scene_sigma_min(struct spa_stereo_upmix_config *config, float value);
void spa_stereo_upmix_config_set_scene_side_lp_hz(struct spa_stereo_upmix_config *config, float value);
void spa_stereo_upmix_config_set_scene_bleed_cancel(struct spa_stereo_upmix_config *config, float value);
void spa_stereo_upmix_config_set_scene_front_keep_db(struct spa_stereo_upmix_config *config, float value);
void spa_stereo_upmix_config_set_scene_centre(struct spa_stereo_upmix_config *config, float value);   /* 0..1 */
void spa_stereo_upmix_config_set_scene_dynamics(struct spa_stereo_upmix_config *config, float value); /* 0..1 */
void spa_stereo_upmix_config_set_scene_rear_floor_db(struct spa_stereo_upmix_config *config, float value); /* 0 = off, 3..20 */
void spa_stereo_upmix_config_set_scene_front_side_keep(struct spa_stereo_upmix_config *config, float value); /* 0 = off, 0.05..0.85 */
void spa_stereo_upmix_config_set_scene_place_commit(struct spa_stereo_upmix_config *config, float value);    /* 0..1 */
void spa_stereo_upmix_config_set_scene_centre_gate(struct spa_stereo_upmix_config *config, float value);     /* 0..1 */
void spa_stereo_upmix_config_set_scene_lookahead(struct spa_stereo_upmix_config *config, uint32_t controls);  /* 0..SPA_SCENE_LOOKAHEAD_MAX */
/* The SCENE backend's whole input-to-output delay with this config: SPA_SCENE_LATENCY_FRAMES + the look-ahead. */
uint32_t spa_stereo_upmix_scene_latency_frames(const struct spa_stereo_upmix_config *config);
/* The calibrated scene the hook ships (both audio paths); a default config is the bare algorithm.
 * What the car plays is this plus the LFE assist (scene_render_hook --vehicle on sets both). */
void spa_stereo_upmix_config_set_vehicle_scene(struct spa_stereo_upmix_config *config);
void spa_stereo_upmix_config_set_profile(struct spa_stereo_upmix_config *config,
                                         enum spa_upmix_profile profile);
void spa_stereo_upmix_config_set_output_channels(struct spa_stereo_upmix_config *config,
                                                 uint32_t channels);
const char *spa_upmix_profile_name(enum spa_upmix_profile profile);
void spa_stereo_upmix_config_set_scene_wide_pair(struct spa_stereo_upmix_config *config, float alpha);

/* SCENE only: install the mask row of the control period that starts now
 * (scene_engine_set_mask: elig/prot[bins] in 0..1, bins 257 or 1025, either
 * NULL).  With a blob configured the backend's own mask runtime does this once
 * per SCENE_MASK_HOP (512) input frames (SPA_SCENE_MASK_PREFILL_FRAMES above);
 * this entry is for tools and tests feeding external rows.  Not realtime-safe
 * against a concurrent process_s16: call it from the audio thread between
 * calls.  Returns OK, NOT_INITIALIZED, or UNSUPPORTED for other backends. */
int spa_stereo_upmix_scene_set_mask(struct spa_stereo_upmix *state,
                                    const float *elig, const float *prot,
                                    int bins);

/* SCENE: the mask net's weight blob (the file written by
 * tools/stereo-upmix-render/port/export_masknet_weights.py, read verbatim),
 * caller owned.  Stored only when bytes == sizeof(struct scene_mask_weights)
 * and the magic and dimensions are the runtime's (scene_mask.h); anything else
 * (NULL included) leaves the config without a mask. */
void spa_stereo_upmix_config_set_scene_mask_blob(struct spa_stereo_upmix_config *config,
                                                 const void *blob, size_t bytes);

/* SCENE: hand the mask net to a worker (spa_scene_mask_worker_provider()).
 * NULL keeps the exact synchronous runtime the tools and the port tests use.
 * Timing with a worker: scene_mask_worker.h. */
void spa_stereo_upmix_config_set_scene_voc(struct spa_stereo_upmix_config *config, struct scene_voc *voc);
void spa_stereo_upmix_config_set_scene_mask_provider(struct spa_stereo_upmix_config *config,
                                                     const struct spa_scene_mask_provider *provider);

/* SCENE: a track change (Now Playing) -> scene_engine_reset(): the next frame
 * fades every place and clears the song memory; statistics, holds and the mask
 * net stream carry on.  Audio-thread only (it touches the engine state): the
 * hook calls it from the thread that also calls process_s16, under the same
 * lock -- audio_hook.c: the type-103 path on a changed APAP transition id
 * inside spa103_observe_extension_locked() (render lock held), the realtime
 * path from spa_rt_upmix_period_locked() (sink lock held) on a flag that the
 * iAP2 NowPlayingUpdate handler (Cinemo's receive thread) raises when the
 * MediaItemPersistentIdentifier changes.  Returns OK, NOT_INITIALIZED, or
 * UNSUPPORTED for other backends (a no-op there). */
int spa_stereo_upmix_scene_track_change(struct spa_stereo_upmix *state);

/* The exact OFF bypass and the SCENE renderer. */
int spa_stereo_upmix_backend_supported(enum spa_stereo_upmix_backend backend);

int spa_stereo_upmix_init(struct spa_stereo_upmix *state,
                          const struct spa_stereo_upmix_config *config);
int spa_stereo_upmix_reset(struct spa_stereo_upmix *state);

/* Convert interleaved PCM2/S16 into interleaved PCM6/S16.  OFF emits
 * [input L, input R, 0, 0, 0, 0] bit-exactly regardless of configured gains.
 * SCENE emits [front L, front R, 0, optional LFE, Ls, Rs]
 * SPA_SCENE_LATENCY_FRAMES late: the first 1024 output frames
 * of a stream are zeros, then output frame i is the engine's render of input
 * frame i - 1024; every call still emits exactly `frames` frames.
 *
 * frames must be <= SPA_STEREO_UPMIX_MAX_FRAMES and pcm6_capacity_frames is a
 * frame count.  The complete PCM input may overlap output, including exact
 * in-place use.  Neither PCM range may overlap the state object.  Validation
 * errors leave output and DSP state unchanged.  Processing allocates nothing. */
int spa_stereo_upmix_process_s16(struct spa_stereo_upmix *state,
                                 const int16_t *pcm2,
                                 size_t frames,
                                 int16_t *pcm6,
                                 size_t pcm6_capacity_frames);

/* process_s16 with a per-frame programme gain (SoundCheck), frame_gain[frames]:
 * SCENE scales each finished frame before its cabin guard, so the guard bounds
 * the level that is played; OFF scales L/R.  The engine and the mask net still
 * see the unscaled input.  NULL is process_s16 exactly. */
int spa_stereo_upmix_process_gain_s16(struct spa_stereo_upmix *state,
                                      const int16_t *pcm2,
                                      size_t frames,
                                      int16_t *pcm6,
                                      size_t pcm6_capacity_frames,
                                      const float *frame_gain);

/* Realtime type-100 stereo S16 input -> native 6-channel S32_LE QSA output:
 * preserves continuous sub-S16 precision through SCENE synthesis and cabin
 * guard instead of quantizing to S16 before the LPASS TX packer. */
int spa_stereo_upmix_process_s16_to_s32(struct spa_stereo_upmix *state,
                                        const int16_t *pcm2,
                                        size_t frames,
                                        int32_t *pcm6,
                                        size_t pcm6_capacity_frames);

/* Unclipped IEEE-754 float32 stereo input (1.0f == 0 dBFS) -> float32 PCM6
 * output for the buffered CarPlay render bus. */
int spa_stereo_upmix_process_gain_f32(struct spa_stereo_upmix *state,
                                      const float *pcm2,
                                      size_t frames,
                                      float *pcm6,
                                      size_t pcm6_capacity_frames,
                                      const float *frame_gain);


/* Profile-0/bank-1 J525 guard matrix, first six inputs x eight buses, row-major.
 * Static storage. Includes the verified -99 dB effective input-matrix floor.
 * spa_stereo_upmix_input_matrix() returns the post-C4B4F/C4ED3 speaker-circuit
 * weights.  For downstream peak detection only; not an acoustic model or an EQ
 * inverse. */
const float *spa_stereo_upmix_input_matrix(void);

#ifdef SPA_STEREO_UPMIX_TESTING
/* Test-only access to the cabin guard. */
void spa_stereo_upmix_test_guard_s16(int16_t sample[6], int adjust_lfe);
/* Test-only: observes every SCENE mask control boundary, right after the
 * net ran on its 512 frames and before any further frame is pushed: pushed =
 * input frames pushed so far (256, 768, 1280, ...), elig/prot = the 257-bin
 * rows installed for the frames that follow, both NULL while the net is
 * priming (nothing installed).  NULL = off.  tools/stereo-upmix-render/
 * scene_render_hook.c --mask-rows writes them for port/test_hook_render.py. */
extern void (*spa_stereo_upmix_test_scene_mask_observer)(uint64_t pushed,
                                                         const float *elig,
                                                         const float *prot);
#endif

#endif /* STEREO_UPMIX_H */
