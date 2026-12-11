/* The centre stage of the scene engine (scene_engine_set_vocal): a centred tone the mask calls vocal
 * moves from L/R to C with its power kept, half of it at frac 0.5, none of a hard-left tone, and
 * frac 0 leaves C exactly silent. */
#include "audio/scene_engine.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static struct scene_state st;
static float in[2 * 48000], out[6 * 50000];

/* A short confident pulse over a dense background charges the 10 ms transfer
 * more than the 30 ms transfer. It must still produce the SAME section latch,
 * including after clearing the masks. Previously the fast transfer could keep
 * that section open for seconds longer. */
static void test_attack_does_not_change_section_decision(void)
{
    static struct scene_state slow, fast;
    struct scene_config cfg;
    float input[2 * SCENE_HOP], output[6 * SCENE_MAX_BLOCK];
    float elig[257], prot[257], voc[257], oth[257], own[257];
    double slow_head = 0.0, fast_head = 0.0;
    int hop, i, different = 0;

    scene_config_defaults(&cfg);
    assert(scene_engine_init(&slow, &cfg) == 0);
    assert(scene_engine_init(&fast, &cfg) == 0);
    scene_engine_set_vocal_attack_ms(&fast, 10.0f);
    for (i = 0; i < 257; i++) { elig[i] = 0.0f; prot[i] = 1.0f; oth[i] = 0.95f; }
    for (hop = 0; hop < 8 * SCENE_SR / SCENE_HOP; hop++) {
        const float v = (hop / 2) % 4 == 0 ? 0.95f : 0.0f;
        size_t n, f;
        for (i = 0; i < 257; i++) { voc[i] = v; own[i] = 1.25f + v; }
        for (i = 0; i < SCENE_HOP; i++)
            input[2 * i] = input[2 * i + 1] = 0.2f * sinf(
                2.0f * 3.14159265f * 1000.0f * (float)(hop * SCENE_HOP + i) / SCENE_SR);
        scene_engine_set_mask(&slow, elig, prot, 257);
        scene_engine_set_mask(&fast, elig, prot, 257);
        scene_engine_set_vocal(&slow, voc, oth, own, 257, 1.0f);
        scene_engine_set_vocal(&fast, voc, oth, own, 257, 1.0f);
        n = scene_engine_push(&slow, input, SCENE_HOP, output, SCENE_MAX_BLOCK);
        if (hop < SCENE_SR / SCENE_HOP)
            for (f = 0; f < n; f++) slow_head += output[6 * f + 2] * output[6 * f + 2];
        n = scene_engine_push(&fast, input, SCENE_HOP, output, SCENE_MAX_BLOCK);
        if (hop < SCENE_SR / SCENE_HOP)
            for (f = 0; f < n; f++) fast_head += output[6 * f + 2] * output[6 * f + 2];
        assert(slow.gate_state == fast.gate_state);
        assert(slow.gate_cnt == fast.gate_cnt);
        assert(slow.gate_g == fast.gate_g);
        assert(slow.e_dif == fast.e_dif && slow.e_sum == fast.e_sum);
        assert(slow.voc_band == fast.voc_band);  /* INTENSE rear-floor confidence stays unchanged too */
        if (fabsf(slow.e_voc[21] - fast.e_voc[21]) > 0.01f) different++;
    }
    assert(slow.gate_state == 0 && slow.gate_g == 0.0f);
    assert(different > 100 && fast_head > 1.05 * slow_head);

    scene_engine_reset(&slow);  /* gapless track event keeps the running posterior */
    scene_engine_reset(&fast);
    (void)scene_engine_push(&slow, input, SCENE_HOP, output, SCENE_MAX_BLOCK);
    (void)scene_engine_push(&fast, input, SCENE_HOP, output, SCENE_MAX_BLOCK);
    assert(slow.gate_state == 1 && fast.gate_state == 1);
    assert(slow.gate_g == fast.gate_g && slow.e_dif == fast.e_dif);
    assert(slow.voc_band == fast.voc_band);

    scene_engine_clear_mask(&slow);
    scene_engine_clear_mask(&fast);
    memset(voc, 0, sizeof voc);
    scene_engine_set_mask(&slow, elig, prot, 257);
    scene_engine_set_mask(&fast, elig, prot, 257);
    scene_engine_set_vocal(&slow, voc, oth, own, 257, 1.0f);
    scene_engine_set_vocal(&fast, voc, oth, own, 257, 1.0f);
    (void)scene_engine_push(&slow, input, SCENE_HOP, output, SCENE_MAX_BLOCK);
    (void)scene_engine_push(&fast, input, SCENE_HOP, output, SCENE_MAX_BLOCK);
    assert(fabsf(slow.e_dif + 0.95f) < 1e-6f);
    assert(slow.e_dif == fast.e_dif && slow.gate_state == 1 && fast.gate_state == 1);

    {
        const float transfer_attack = fast.a_vatt;
        scene_engine_reset_state(&fast);  /* full stream reset clears both posterior histories */
        assert(fast.a_vatt == transfer_attack);
        scene_engine_set_mask(&fast, elig, prot, 257);
        scene_engine_set_vocal(&fast, voc, oth, own, 257, 1.0f);
        (void)scene_engine_push(&fast, input, SCENE_HOP, output, SCENE_MAX_BLOCK);
        /* A cold stream first analyses zero padding, so the1s band EMA starts
         * from zero rather than immediately reaching -other. No vocal history
         * may survive it. */
        assert(fast.e_dif <= 0.0f && fast.voc_band == 0.0f && fast.gate_state == 1);
    }
}

/* RMS per channel over the second half second; the mask says "all vocal, protected" every control */
static void run_mode(float frac, int clean_matrix, double rms[6])
{
    struct scene_config cfg;
    float elig[257], prot[257], voc[257];
    size_t n = 0, f;
    int c, b, i;

    scene_config_defaults(&cfg);
    assert(scene_engine_init(&st, &cfg) == 0);
    st.centre_clean_matrix = clean_matrix;
    for (i = 0; i < 257; i++) { elig[i] = 0.0f; prot[i] = 1.0f; voc[i] = 1.0f; }
    for (b = 0; b < 48000 / 512; b++) {
        scene_engine_set_mask(&st, elig, prot, 257);
        scene_engine_set_vocal(&st, voc, NULL, NULL, 257, frac);   /* NULL gate rows: the gate stays inert */
        n += scene_engine_push(&st, in + 2 * 512 * b, 512, out + 6 * n, 50000 - n);
    }
    for (c = 0; c < 6; c++) rms[c] = 0.0;
    for (f = 24000; f < n; f++)
        for (c = 0; c < 6; c++) rms[c] += (double)out[6 * f + c] * out[6 * f + c];
    for (c = 0; c < 6; c++) rms[c] = sqrt(rms[c] / (double)(n - 24000));
}

static void run(float frac, double rms[6])
{
    run_mode(frac, 0, rms);
}

/* clear_512 clean diagonal matrix: Bus_L = -2 dB * L, Bus_C = -3 dB * C, zero crosstalk.
 * Vocal transfer caps at 65% to C (retaining 35% chest warmth in front doors) and preserves
 * constant acoustic power across partial and full moves (no -3 dB dip). */
static void test_clean_matrix_constant_power(void)
{
    double off[6], half[6], on[6];
    const double a = pow(10.0, -2.0 / 20.0);
    const double d = pow(10.0, -3.0 / 20.0);
    double p_ref, p_half, p_on;
    int i;

    for (i = 0; i < 48000; i++)
        in[2 * i] = in[2 * i + 1] = 0.3f * sinf(2.0f * 3.14159265f * 1000.0f * (float)i / 48000.0f);
    run_mode(0.0f, 1, off);
    run_mode(0.5f, 1, half);
    run_mode(1.0f, 1, on);

    assert(off[2] == 0.0);
    assert(fabs(on[0] / off[0] - sqrt(0.35)) < 0.03);
    assert(fabs(on[1] / off[1] - sqrt(0.35)) < 0.03);
    assert(fabs(half[0] / off[0] - sqrt(0.675)) < 0.03);

    p_ref  = a * a * (off[0] * off[0] + off[1] * off[1]);
    p_half = a * a * (half[0] * half[0] + half[1] * half[1]) + d * d * half[2] * half[2];
    p_on   = a * a * (on[0] * on[0] + on[1] * on[1]) + d * d * on[2] * on[2];
    assert(fabs(p_half - p_ref) < 0.03 * p_ref);
    assert(fabs(p_on   - p_ref) < 0.03 * p_ref);

    for (i = 0; i < 48000; i++) in[2 * i + 1] = 0.0f;
    run_mode(1.0f, 1, on);
    assert(on[2] < 0.05 * on[0]);
}

int main(void)
{
    double off[6], on[6], half[6], p_off;
    int i;

    for (i = 0; i < 48000; i++)
        in[2 * i] = in[2 * i + 1] = 0.3f * sinf(2.0f * 3.14159265f * 1000.0f * (float)i / 48000.0f);
    run(0.0f, off); run(1.0f, on); run(0.5f, half);
    p_off = off[0] * off[0] + off[1] * off[1];
    assert(off[2] == 0.0);                                        /* off: C exactly silent */
    assert(on[0] < 0.05 * off[0] && on[1] < 0.05 * off[1]);       /* 1: the centred tone leaves L/R */
    assert(fabs(on[2] * on[2] - p_off) < 0.02 * p_off);           /* ... with its power */
    assert(fabs(half[0] - 0.5 * off[0]) < 0.03 * off[0]);         /* 0.5: L/R at -6 dB */
    /* The C-only coherent cap intentionally replaces constant raw PCM power
     * for partial moves. Independently test actual nominal A07 front/centre
     * node voltages on this coherent tone, including the unchanged endpoints. */
    {
        const double a = pow(10.0, -2.0/20.0), c = pow(10.0, -6.0/20.0);
        const double b = pow(10.0, -8.0/20.0), d = pow(10.0, -3.0/20.0);
        const double front = a*half[0] + c*half[2];
        const double centre = b*(half[0]+half[1]) + d*half[2];
        assert(fabs(front-a*off[0]) < 0.03*a*off[0]);
        assert(centre >= 0.97*2.0*b*off[0]);
        assert(centre <= 1.03*d*sqrt(p_off));
    }
    for (i = 0; i < 48000; i++) in[2 * i + 1] = 0.0f;            /* hard left: not centred, stays in L */
    run(1.0f, on);
    assert(on[2] < 0.05 * on[0]);
    test_attack_does_not_change_section_decision();
    test_clean_matrix_constant_power();
    printf("scene_centre_test: OK (off silent, centred vocal to C power-kept, half share, panned stays, attack/gate independence, clear_512 constant-power)\n");
    return 0;
}
