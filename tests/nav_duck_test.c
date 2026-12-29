/*
 * nav_duck_test.c — the media gain ramp behind "Navigation Prompt Mixing" (#233).
 *
 * Checks: unity is bit-exact and leaves the buffer untouched, the ramp is
 * monotonic and click-free, lands exactly on the target, is the same on every
 * channel, the release returns to bit-exact unity, ramps are clamped to
 * 50..500 ms, a repeated command re-arms the watchdog, the watchdog releases a
 * duck that is never released, and the S16 stock path matches the S32 one.
 */
#include "audio/nav_duck.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(cond, ...) do { \
    if (!(cond)) { \
        ++failures; \
        fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
        fprintf(stderr, __VA_ARGS__); \
        fputc('\n', stderr); \
    } \
} while (0)

#define PERIOD 256u
#define CH 8u

static int32_t buf[PERIOD * CH];
static int32_t ref[PERIOD * CH];

/* Deterministic, full-scale-ish, different on every channel. */
static void fill(int32_t *p, size_t frames, unsigned channels, uint32_t seed)
{
    size_t i;
    uint32_t x = seed * 2654435761u + 1u;
    for (i = 0; i < frames * channels; ++i) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        p[i] = (int32_t)x;
    }
}

static void unity_is_bit_exact(void)
{
    spa_nav_duck_t d = SPA_NAV_DUCK_INITIALIZER;
    int k;

    for (k = 0; k < 50; ++k) {
        fill(buf, PERIOD, CH, (uint32_t)k);
        memcpy(ref, buf, sizeof buf);
        CHECK(spa_nav_duck_apply_s32(&d, buf, PERIOD, CH) == 0,
              "unity must report no work");
        CHECK(!memcmp(ref, buf, sizeof buf), "unity changed samples");
    }
    CHECK(!spa_nav_duck_lowered(&d), "initial state is lowered");
    CHECK(d.loweredFrames == 0, "unity counted lowered frames");
}

/* Track gains with a constant input so the per-frame gain is visible. */
static void ramp_shape(uint32_t targetQ15, uint32_t rampMs)
{
    spa_nav_duck_t d = SPA_NAV_DUCK_INITIALIZER;
    const int32_t one = INT32_C(1) << 30;     /* sample value == Q30 unity */
    uint32_t rampFrames = spa_nav_duck_clamp_ramp_ms(rampMs);
    int32_t prev = one, maxStep = 0;
    size_t frame = 0, reached = (size_t)-1;
    int32_t expected = (int32_t)(targetQ15 << 15);
    int k;
    size_t i;
    unsigned c;

    rampFrames = ((rampFrames + 1u) / 2u) * 2u * 48u;
    spa_nav_duck_command(&d, targetQ15, rampMs);
    CHECK(spa_nav_duck_lowered(&d), "command did not lower");
    for (k = 0; k < 120; ++k) {
        for (i = 0; i < PERIOD * CH; ++i) buf[i] = one;
        CHECK(spa_nav_duck_apply_s32(&d, buf, PERIOD, CH) == 1, "lowered period skipped");
        for (i = 0; i < PERIOD; ++i, ++frame) {
            int32_t v = buf[i * CH];
            int32_t step = prev - v;
            for (c = 1; c < CH; ++c)
                CHECK(buf[i * CH + c] == v, "channel %u differs at frame %lu", c,
                      (unsigned long)frame);
            CHECK(v <= prev, "ramp down is not monotonic at frame %lu", (unsigned long)frame);
            if (step > maxStep) maxStep = step;
            if (v == expected && reached == (size_t)-1) reached = frame;
            prev = v;
        }
    }
    CHECK(prev == expected, "ramp ended at %ld, want %ld", (long)prev, (long)expected);
    CHECK(reached == rampFrames, "target reached at frame %lu, want %lu",
          (unsigned long)reached, (unsigned long)rampFrames);
    /* Click-free: no frame-to-frame step larger than the even share (+1 for rounding). */
    {
        int64_t evenShare = ((int64_t)one - expected) / (int64_t)rampFrames;
        CHECK(maxStep <= evenShare + 2 + ((int64_t)one - expected) % (int64_t)rampFrames,
              "largest step %ld exceeds even share %ld", (long)maxStep, (long)evenShare);
    }

    /* Release: back up, monotonic, then bit-exact again. */
    spa_nav_duck_command(&d, SPA_NAV_DUCK_UNITY_Q15, rampMs);
    CHECK(!spa_nav_duck_lowered(&d), "release still lowered");
    for (k = 0; k < 120; ++k) {
        for (i = 0; i < PERIOD * CH; ++i) buf[i] = one;
        spa_nav_duck_apply_s32(&d, buf, PERIOD, CH);
        for (i = 0; i < PERIOD; ++i) {
            CHECK(buf[i * CH] >= prev, "ramp up is not monotonic");
            prev = buf[i * CH];
        }
    }
    CHECK(prev == one, "release ended at %ld", (long)prev);
    fill(buf, PERIOD, CH, 99u);
    memcpy(ref, buf, sizeof buf);
    CHECK(spa_nav_duck_apply_s32(&d, buf, PERIOD, CH) == 0, "released still works");
    CHECK(!memcmp(ref, buf, sizeof buf), "released is not bit-exact");
}

static void scale_is_exact(void)
{
    spa_nav_duck_t d = SPA_NAV_DUCK_INITIALIZER;
    size_t i;
    int k;

    /* Ramp to -8 dB, then check settled samples against the formula. */
    spa_nav_duck_command(&d, 13045u, 50u);
    for (k = 0; k < 20; ++k) {
        fill(buf, PERIOD, CH, (uint32_t)k);
        spa_nav_duck_apply_s32(&d, buf, PERIOD, CH);
    }
    fill(buf, PERIOD, CH, 7u);
    memcpy(ref, buf, sizeof buf);
    spa_nav_duck_apply_s32(&d, buf, PERIOD, CH);
    for (i = 0; i < PERIOD * CH; ++i) {
        int64_t want = ((int64_t)ref[i] * ((int64_t)13045 << 15) + (INT64_C(1) << 29)) >> 30;
        CHECK(buf[i] == (int32_t)want, "sample %lu", (unsigned long)i);
    }
    /* Extremes cannot overflow at gain < 1. */
    CHECK(spa_nav_duck_scale_s32(INT32_MIN, SPA_NAV_DUCK_UNITY_Q30) == INT32_MIN, "min");
    CHECK(spa_nav_duck_scale_s32(INT32_MAX, SPA_NAV_DUCK_UNITY_Q30) == INT32_MAX, "max");
    CHECK(spa_nav_duck_scale_s32(INT32_MIN, SPA_NAV_DUCK_UNITY_Q30 - 1) > INT32_MIN, "min-1");
}

static void s16_matches_s32(void)
{
    spa_nav_duck_t a = SPA_NAV_DUCK_INITIALIZER, b = SPA_NAV_DUCK_INITIALIZER;
    int16_t in[PERIOD * 2], out[PERIOD * 2];
    int32_t wide[PERIOD * 2];
    size_t i;
    int k;

    /* Unity: no work, and out is left alone (the caller passes stock's buffer). */
    for (i = 0; i < PERIOD * 2; ++i) { in[i] = (int16_t)(i * 37 - 9000); out[i] = 0x5A5A; }
    CHECK(spa_nav_duck_apply_s16(&a, in, out, PERIOD, 2) == 0, "s16 unity did work");
    CHECK(out[0] == 0x5A5A, "s16 unity wrote output");

    spa_nav_duck_command(&a, 20675u, 120u);
    spa_nav_duck_command(&b, 20675u, 120u);
    for (k = 0; k < 30; ++k) {
        for (i = 0; i < PERIOD * 2; ++i) {
            in[i] = (int16_t)((int)((i * 7919u + (unsigned)k * 104729u) & 0xFFFFu) - 32768);
            wide[i] = in[i];
        }
        CHECK(spa_nav_duck_apply_s16(&a, in, out, PERIOD, 2) == 1, "s16 lowered skipped");
        spa_nav_duck_apply_s32(&b, wide, PERIOD, 2);
        for (i = 0; i < PERIOD * 2; ++i)
            CHECK(out[i] == (int16_t)wide[i], "s16/s32 differ at %d/%lu", k, (unsigned long)i);
        for (i = 0; i < PERIOD * 2; ++i)
            CHECK(in[i] == (int16_t)((int)((i * 7919u + (unsigned)k * 104729u) & 0xFFFFu) - 32768),
                  "s16 modified its input");
    }
}

static void clamp_and_encoding(void)
{
    spa_nav_duck_t d = SPA_NAV_DUCK_INITIALIZER;

    CHECK(spa_nav_duck_clamp_ramp_ms(0) == 50u, "clamp 0");
    CHECK(spa_nav_duck_clamp_ramp_ms(49) == 50u, "clamp 49");
    CHECK(spa_nav_duck_clamp_ramp_ms(300) == 300u, "clamp 300");
    CHECK(spa_nav_duck_clamp_ramp_ms(501) == 500u, "clamp 501");
    CHECK(spa_nav_duck_clamp_ramp_ms(60000) == 500u, "clamp big");

    spa_nav_duck_command(&d, 40000u, 5000u);   /* above unity, too long */
    CHECK(spa_nav_duck_command_target(d.command) == SPA_NAV_DUCK_UNITY_Q15, "target clamp");
    CHECK(((d.command >> 16) & 0xFFu) * 2u == 500u, "ramp field %u",
          (unsigned)(((d.command >> 16) & 0xFFu) * 2u));
    spa_nav_duck_command(&d, 13045u, 10u);
    CHECK(((d.command >> 16) & 0xFFu) * 2u == 50u, "short ramp field");
    spa_nav_duck_begin(&d, 1);
    CHECK(d.rampLeft == 50u * 48u, "50 ms ramp is %u frames", (unsigned)d.rampLeft);

    CHECK(spa_nav_duck_q15_from_ratio(1.0) == 32768u, "ratio 1");
    CHECK(spa_nav_duck_q15_from_ratio(0.0) == 0u, "ratio 0");
    CHECK(spa_nav_duck_q15_from_ratio(0.398107) == 13045u, "ratio -8 dB = %u",
          (unsigned)spa_nav_duck_q15_from_ratio(0.398107));
    CHECK(spa_nav_duck_q15_from_ratio(0.630957) == 20675u, "ratio -4 dB");
}

static void nested_retarget(void)
{
    spa_nav_duck_t d = SPA_NAV_DUCK_INITIALIZER;
    int k;

    /* Duck, then a deeper duck mid-ramp: continue from where the gain is. */
    spa_nav_duck_command(&d, 20675u, 500u);
    spa_nav_duck_begin(&d, 0);
    for (k = 0; k < 4800; ++k) spa_nav_duck_next_gain(&d);
    {
        int32_t mid = d.gainQ30, g;
        CHECK(mid < SPA_NAV_DUCK_UNITY_Q30 && mid > (int32_t)(20675u << 15), "mid-ramp");
        spa_nav_duck_command(&d, 13045u, 100u);
        spa_nav_duck_begin(&d, 0);
        g = spa_nav_duck_next_gain(&d);
        CHECK(g == mid, "retarget jumped from %ld to %ld", (long)mid, (long)g);
        for (k = 0; k < 4800; ++k) g = spa_nav_duck_next_gain(&d);
        CHECK(g == (int32_t)(13045u << 15), "retarget did not land");
    }
}

static void watchdog(void)
{
    spa_nav_duck_t d = SPA_NAV_DUCK_INITIALIZER;
    uint64_t written = 0;

    spa_nav_duck_command(&d, 13045u, 100u);
    while (written < SPA_NAV_DUCK_WATCHDOG_FRAMES + 48000u) {
        fill(buf, PERIOD, CH, 1u);
        spa_nav_duck_apply_s32(&d, buf, PERIOD, CH);
        written += PERIOD;
        /* A repeated identical command at 30 s re-arms the watchdog. */
        if (written == 30u * 48000u / PERIOD * PERIOD) {
            spa_nav_duck_command(&d, 13045u, 100u);
        }
        CHECK(!d.watchdogTripped, "watchdog tripped at %lu frames despite the re-arm",
              (unsigned long)written);
    }
    CHECK(d.gainQ30 == (int32_t)(13045u << 15), "duck did not hold for 61 s");

    /* Now leave it alone past 60 s from the re-arm. */
    while (written < 30u * 48000u + SPA_NAV_DUCK_WATCHDOG_FRAMES + 48000u) {
        spa_nav_duck_apply_s32(&d, buf, PERIOD, CH);
        written += PERIOD;
    }
    CHECK(d.watchdogTripped, "watchdog never tripped");
    CHECK(d.gainQ30 == SPA_NAV_DUCK_UNITY_Q30 && d.rampLeft == 0, "watchdog left gain at %ld",
          (long)d.gainQ30);
    fill(buf, PERIOD, CH, 3u);
    memcpy(ref, buf, sizeof buf);
    CHECK(spa_nav_duck_apply_s32(&d, buf, PERIOD, CH) == 0, "after watchdog still works");
    CHECK(!memcmp(ref, buf, sizeof buf), "after watchdog not bit-exact");

    /* A later real duck works again. */
    spa_nav_duck_command(&d, 13045u, 50u);
    CHECK(spa_nav_duck_apply_s32(&d, buf, PERIOD, CH) == 1, "duck after watchdog ignored");
    CHECK(!d.watchdogTripped, "new command did not clear the watchdog");
}

static void edge_inputs(void)
{
    spa_nav_duck_t d = SPA_NAV_DUCK_INITIALIZER;

    spa_nav_duck_command(&d, 0u, 50u);   /* full mute target is allowed */
    CHECK(spa_nav_duck_apply_s32(&d, NULL, PERIOD, CH) == 0, "null buffer");
    CHECK(spa_nav_duck_apply_s32(&d, buf, 0, CH) == 0, "zero frames");
    CHECK(spa_nav_duck_apply_s32(&d, buf, PERIOD, 0) == 0, "zero channels");
    CHECK(spa_nav_duck_apply_s16(&d, NULL, NULL, PERIOD, 2) == 0, "null s16");
    {
        int k;
        for (k = 0; k < 20; ++k) spa_nav_duck_apply_s32(&d, buf, PERIOD, CH);
        CHECK(d.gainQ30 == 0, "mute target not reached");
        fill(buf, PERIOD, CH, 5u);
        spa_nav_duck_apply_s32(&d, buf, PERIOD, CH);
        CHECK(buf[0] == 0 && buf[PERIOD * CH - 1] == 0, "mute not silent");
    }
}

int main(void)
{
    unity_is_bit_exact();
    ramp_shape(13045u, 300u);   /* Gentle */
    ramp_shape(20675u, 300u);   /* Minimal */
    ramp_shape(13045u, 50u);
    ramp_shape(13045u, 500u);
    ramp_shape(1u, 77u);        /* odd ramp, nearly silent target */
    scale_is_exact();
    s16_matches_s32();
    clamp_and_encoding();
    nested_retarget();
    watchdog();
    edge_inputs();
    if (failures) {
        fprintf(stderr, "nav_duck_test: %d failure(s)\n", failures);
        return 1;
    }
    puts("OK");
    return 0;
}
