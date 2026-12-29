/*
 * nav_duck.h — gentle lowering of CarPlay media under navigation prompts (#233).
 *
 * With the MMI row "Navigation Prompt Mixing" on Gentle or Minimal, Java does
 * not ask the car for its fixed LOWERING connection when iOS calls duckAudio
 * while CarPlay media is playing.  It sends CMD_NAV_DUCK instead, and the
 * media writer lowers mpl5_dio_ent itself by a few dB, then restores it on
 * unduckAudio.
 *
 * Threads: control threads (the bus reader, the bus heartbeat) only publish a
 * command word with spa_nav_duck_command().  Everything else runs on the media
 * writer under the media I/O lock, so the ramp state has a single owner.
 *
 *   command word = [seq:8][ramp in 2 ms units:8][target gain Q15:16]
 *
 * The sequence makes a repeated identical command a new one (it re-arms the
 * watchdog).  A gain of 32768 (Q15 1.0) is unity.
 *
 * At unity with no ramp in progress the apply functions return before
 * touching the buffer: the samples stay bit-exact.  The ramp is linear in
 * amplitude, per frame, identical on every channel, so there is no step to
 * click on.  The gain is never above 1.0, so no sample can overflow.
 *
 * Safety: a duck that is never released (iOS lost, Java lost) returns to unity
 * on its own after SPA_NAV_DUCK_WATCHDOG_FRAMES of written media.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */
#ifndef NAV_DUCK_H
#define NAV_DUCK_H

#include <stddef.h>
#include <stdint.h>

#define SPA_NAV_DUCK_UNITY_Q15        32768u
#define SPA_NAV_DUCK_UNITY_Q30        (INT32_C(1) << 30)
#define SPA_NAV_DUCK_RATE_HZ          48000u
#define SPA_NAV_DUCK_RAMP_MIN_MS      50u
#define SPA_NAV_DUCK_RAMP_MAX_MS      500u
/* Return to unity after a lost release, a bus loss or the watchdog. */
#define SPA_NAV_DUCK_RESET_RAMP_MS    200u
/* 60 s of media written while lowered.  Prompts last a few seconds. */
#define SPA_NAV_DUCK_WATCHDOG_FRAMES  (UINT64_C(60) * SPA_NAV_DUCK_RATE_HZ)

typedef struct {
    /* Published by control threads; read by the writer. */
    uint32_t command;
    /* Writer-only state below. */
    uint32_t applied;        /* last command consumed */
    int32_t gainQ30;         /* gain of the next frame */
    int32_t targetQ30;
    int32_t stepQ30;         /* per-frame change while rampLeft > 0 */
    uint32_t rampLeft;       /* frames until gainQ30 == targetQ30 */
    uint64_t loweredFrames;  /* frames written below unity since the command */
    int watchdogTripped;     /* the current command was released by the watchdog */
} spa_nav_duck_t;

#define SPA_NAV_DUCK_INITIALIZER { SPA_NAV_DUCK_UNITY_Q15, SPA_NAV_DUCK_UNITY_Q15, \
    SPA_NAV_DUCK_UNITY_Q30, SPA_NAV_DUCK_UNITY_Q30, 0, 0u, 0u, 0 }

static inline void spa_nav_duck_init(spa_nav_duck_t *d)
{
    static const spa_nav_duck_t init = SPA_NAV_DUCK_INITIALIZER;
    *d = init;
}

static inline uint32_t spa_nav_duck_clamp_ramp_ms(uint32_t ms)
{
    if (ms < SPA_NAV_DUCK_RAMP_MIN_MS) return SPA_NAV_DUCK_RAMP_MIN_MS;
    if (ms > SPA_NAV_DUCK_RAMP_MAX_MS) return SPA_NAV_DUCK_RAMP_MAX_MS;
    return ms;
}

/* Control side: publish a new target.  Safe from any thread. */
static inline void spa_nav_duck_command(spa_nav_duck_t *d, uint32_t targetQ15,
                                        uint32_t rampMs)
{
    uint32_t old, next, units;

    if (targetQ15 > SPA_NAV_DUCK_UNITY_Q15) targetQ15 = SPA_NAV_DUCK_UNITY_Q15;
    units = (spa_nav_duck_clamp_ramp_ms(rampMs) + 1u) / 2u;
    old = __atomic_load_n(&d->command, __ATOMIC_ACQUIRE);
    do {
        next = (((old >> 24) + 1u) << 24) | (units << 16) | targetQ15;
    } while (!__atomic_compare_exchange_n(&d->command, &old, next, 0,
                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
}

static inline uint32_t spa_nav_duck_command_target(uint32_t command)
{
    uint32_t q15 = command & 0xFFFFu;
    return q15 > SPA_NAV_DUCK_UNITY_Q15 ? SPA_NAV_DUCK_UNITY_Q15 : q15;
}

static inline int spa_nav_duck_lowered(const spa_nav_duck_t *d)
{
    return spa_nav_duck_command_target(__atomic_load_n(&d->command, __ATOMIC_ACQUIRE))
           < SPA_NAV_DUCK_UNITY_Q15;
}

/* Writer side: start a ramp from the current gain to targetQ30. */
static inline void spa_nav_duck_ramp_to(spa_nav_duck_t *d, int32_t targetQ30,
                                        uint32_t rampMs)
{
    uint32_t frames = rampMs * (SPA_NAV_DUCK_RATE_HZ / 1000u);
    int64_t delta = (int64_t)targetQ30 - (int64_t)d->gainQ30;

    d->targetQ30 = targetQ30;
    if (!frames || !delta) {
        d->gainQ30 = targetQ30;
        d->stepQ30 = 0;
        d->rampLeft = 0;
        return;
    }
    d->stepQ30 = (int32_t)(delta / (int64_t)frames);
    d->rampLeft = frames;
}

/* Writer side, once per period before the samples: take a new command and run
 * the watchdog.  Returns nonzero when this period needs a gain. */
static inline int spa_nav_duck_begin(spa_nav_duck_t *d, size_t frames)
{
    uint32_t cmd = __atomic_load_n(&d->command, __ATOMIC_ACQUIRE);

    if (cmd != d->applied) {
        uint32_t targetQ15 = spa_nav_duck_command_target(cmd);
        uint32_t rampMs = ((cmd >> 16) & 0xFFu) * 2u;

        d->applied = cmd;
        d->loweredFrames = 0;
        d->watchdogTripped = 0;
        spa_nav_duck_ramp_to(d, (int32_t)(targetQ15 << 15), rampMs);
    }
    if (d->targetQ30 < SPA_NAV_DUCK_UNITY_Q30 && !d->watchdogTripped) {
        d->loweredFrames += frames;
        if (d->loweredFrames > SPA_NAV_DUCK_WATCHDOG_FRAMES) {
            d->watchdogTripped = 1;
            spa_nav_duck_ramp_to(d, SPA_NAV_DUCK_UNITY_Q30, SPA_NAV_DUCK_RESET_RAMP_MS);
        }
    }
    return d->rampLeft != 0 || d->gainQ30 != SPA_NAV_DUCK_UNITY_Q30;
}

/* Gain of the next frame, then advance the ramp by one frame. */
static inline int32_t spa_nav_duck_next_gain(spa_nav_duck_t *d)
{
    int32_t g = d->gainQ30;

    if (d->rampLeft) {
        if (--d->rampLeft == 0) d->gainQ30 = d->targetQ30;
        else d->gainQ30 += d->stepQ30;
    }
    return g;
}

static inline int32_t spa_nav_duck_scale_s32(int32_t x, int32_t gQ30)
{
    return (int32_t)(((int64_t)x * gQ30 + (INT64_C(1) << 29)) >> 30);
}

/* Interleaved S32 media (the expanded 2.0 / 5.1 / 5.1.2 sink), after upmix. */
static inline int spa_nav_duck_apply_s32(spa_nav_duck_t *d, int32_t *samples,
                                         size_t frames, unsigned channels)
{
    size_t f;
    unsigned c;

    if (!samples || !frames || !channels) return 0;
    if (!spa_nav_duck_begin(d, frames)) return 0;
    for (f = 0; f < frames; ++f) {
        int32_t g = spa_nav_duck_next_gain(d);
        int32_t *frame = samples + f * channels;

        if (g == SPA_NAV_DUCK_UNITY_Q30) continue;
        for (c = 0; c < channels; ++c)
            frame[c] = spa_nav_duck_scale_s32(frame[c], g);
    }
    return 1;
}

/* Interleaved S16 media (stock geometry: the hook does not expand the sink). */
static inline int spa_nav_duck_apply_s16(spa_nav_duck_t *d, const int16_t *in,
                                         int16_t *out, size_t frames,
                                         unsigned channels)
{
    size_t f;
    unsigned c;

    if (!in || !out || !frames || !channels) return 0;
    if (!spa_nav_duck_begin(d, frames)) return 0;
    for (f = 0; f < frames; ++f) {
        int32_t g = spa_nav_duck_next_gain(d);
        const int16_t *src = in + f * channels;
        int16_t *dst = out + f * channels;

        for (c = 0; c < channels; ++c)
            dst[c] = (int16_t)spa_nav_duck_scale_s32(src[c], g);
    }
    return 1;
}

/* Q15 of a linear amplitude ratio (0..1), for tools and tests. */
static inline uint32_t spa_nav_duck_q15_from_ratio(double ratio)
{
    double q;
    if (!(ratio > 0.0)) return 0u;
    if (ratio >= 1.0) return SPA_NAV_DUCK_UNITY_Q15;
    q = ratio * 32768.0 + 0.5;
    return (uint32_t)q;
}

#endif /* NAV_DUCK_H */
