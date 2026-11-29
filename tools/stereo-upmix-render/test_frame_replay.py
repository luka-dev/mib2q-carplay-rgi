#!/usr/bin/env python3
"""CPU verification suite for tools/stereo-upmix-render/frame_replay.py."""
import argparse
import ctypes
from pathlib import Path
import subprocess
import sys
import tempfile

import numpy as np

THIS_DIR = Path(__file__).resolve().parent
if str(THIS_DIR) not in sys.path:
    sys.path.insert(0, str(THIS_DIR))

import centre_replay as cr
import frame_replay as fr

BINS = fr.BINS


def _compile_uninstrumented(source: Path, out: Path):
    """Compile unmodified hook/audio/scene_engine.c directly for parity testing."""
    wrapper = r'''
#include <stdlib.h>
#include <string.h>
#include "scene_engine.h"

void *orig_create(const struct scene_config *cfg, float front_side_keep, float place_commit,
                  float amb_uncold, float tx_scale, float centre_scale, int gate_on, float vocal_attack_ms)
{
    struct scene_state *s = calloc(1, sizeof *s);
    struct scene_config c = *cfg;
    if (!s) return NULL;
    if (scene_engine_init(s, &c) != 0) { free(s); return NULL; }
    s->front_side_keep = front_side_keep;
    s->place_commit = place_commit;
    s->amb_uncold = amb_uncold;
    s->tx_scale = tx_scale;
    s->centre_scale = centre_scale;
    s->gate_on = gate_on ? 1 : 0;
    scene_engine_set_vocal_attack_ms(s, vocal_attack_ms);
    return s;
}

void orig_destroy(void *p) { free(p); }

int orig_run(void *p, int frames, const scene_cpx *mix_spec,
             const float *rear_elig, const float *rear_prot,
             const float *vocal_rows, int voc_bins, float centre_frac, scene_cpx *out5)
{
    struct scene_state *s = (struct scene_state *)p;
    int t;
    for (t = 0; t < frames; t++) {
        int c = t / 2;
        const scene_cpx *L = mix_spec + t * 2 * SCENE_BINS;
        const scene_cpx *R = L + SCENE_BINS;
        scene_cpx *dst = out5 + t * 5 * SCENE_BINS;
        if (rear_elig || rear_prot) {
            scene_engine_set_mask(s,
                                  rear_elig ? rear_elig + c * 257 : NULL,
                                  rear_prot ? rear_prot + c * 257 : NULL,
                                  257);
        } else {
            s->have_mask = 0;
        }
        if (vocal_rows && voc_bins == 257) {
            const float *vr = vocal_rows + c * 3 * 257;
            scene_engine_set_vocal(s, vr, vr + 257, vr + 514, 257, centre_frac);
        } else {
            s->have_voc = 0;
        }
        scene_engine_frame(s, L, R, t);
        memcpy(dst,                s->subL,  SCENE_BINS * sizeof(scene_cpx));
        memcpy(dst + SCENE_BINS,   s->subR,  SCENE_BINS * sizeof(scene_cpx));
        memcpy(dst + 2*SCENE_BINS, s->rearL, SCENE_BINS * sizeof(scene_cpx));
        memcpy(dst + 3*SCENE_BINS, s->rearR, SCENE_BINS * sizeof(scene_cpx));
        if (s->centre_on)
            memcpy(dst + 4*SCENE_BINS, s->ctrX, SCENE_BINS * sizeof(scene_cpx));
        else
            memset(dst + 4*SCENE_BINS, 0, SCENE_BINS * sizeof(scene_cpx));
    }
    return 0;
}
'''
    out.mkdir(parents=True, exist_ok=True)
    gen = out / 'orig_driver.c'
    gen.write_text(wrapper)
    lib_path = out / ('orig_scene.dylib' if sys.platform == 'darwin' else 'orig_scene.so')
    subprocess.run(
        [
            'cc', '-O2', '-std=gnu99', '-ffp-contract=off', '-fPIC', '-shared',
            '-I' + str(source),
            str(gen),
            str(source / 'scene_engine.c'),
            str(source / 'scene_engine_math.c'),
            str(source / 'scene_clusters.c'),
            '-lm', '-o', str(lib_path),
        ],
        check=True,
    )
    olib = ctypes.CDLL(str(lib_path))
    f32_p = ctypes.POINTER(ctypes.c_float)
    olib.orig_create.argtypes = [
        ctypes.POINTER(fr.SceneConfig),
        ctypes.c_float, ctypes.c_float, ctypes.c_float,
        ctypes.c_float, ctypes.c_float, ctypes.c_int, ctypes.c_float,
    ]
    olib.orig_create.restype = ctypes.c_void_p
    olib.orig_destroy.argtypes = [ctypes.c_void_p]
    olib.orig_destroy.restype = None
    olib.orig_run.argtypes = [
        ctypes.c_void_p, ctypes.c_int, f32_p, f32_p, f32_p, f32_p,
        ctypes.c_int, ctypes.c_float, f32_p,
    ]
    olib.orig_run.restype = ctypes.c_int
    return olib


def _rand_cpx(rng, shape, scale=1.0):
    arr = rng.normal(scale=scale, size=shape + (2,)).astype(np.float32)
    return np.ascontiguousarray(arr.view(np.complex64)[..., 0])


def _intense_like_kwargs():
    return dict(
        cfg_overrides=dict(
            alpha=1.0,
            inst_alpha=1.0,
            duck_depth=0.10,
            side_lp_hz=12000.0,
            surround=0.85,
            front_keep_db=4.5,
            wide_pair=1,
            wide_pair_alpha=0.55,
            inst_gamma_lo=1.5,
            bleed_cancel=0.15,
        ),
        front_side_keep=0.50,
        place_commit=1.0,
        amb_uncold=1.0,
        gate_on=True,
    )


def test_original_c_parity(lib, source: Path, tmp: Path):
    olib = _compile_uninstrumented(source, tmp / 'orig')
    clib = cr.build(source, tmp / 'centre')

    rng = np.random.default_rng(101)
    T = 80
    v = _rand_cpx(rng, (T, 2, BINS))
    o = _rand_cpx(rng, (T, 2, BINS))
    mix = np.ascontiguousarray(v + o, dtype=np.complex64)
    elig = rng.uniform(0, 1, (T // 2, 257)).astype(np.float32)
    prot = rng.uniform(0, 1, (T // 2, 257)).astype(np.float32)
    voc257 = rng.uniform(0, 1, (T // 2, 3, 257)).astype(np.float32)
    voc257[:, 2] = voc257[:, :2].sum(1) + 0.3

    # 1a. Normal + Intense-like coarse257 parity against un-instrumented scene_engine.c
    for label, kw in [('normal', {}), ('intense_like', _intense_like_kwargs())]:
        res = fr.run(lib, v, o, elig, prot, voc257, **kw)
        cfg = fr.default_config(lib, **kw.get('cfg_overrides', {}))
        ptr = olib.orig_create(
            ctypes.byref(cfg),
            kw.get('front_side_keep', 0.0),
            kw.get('place_commit', 0.0),
            kw.get('amb_uncold', 0.0),
            1.0, 1.0, 1, 30.0,
        )
        assert ptr
        out5 = np.empty((T, 5, BINS), dtype=np.complex64)
        rc = olib.orig_run(
            ptr, T,
            mix.view(np.float32).ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
            elig.ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
            prot.ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
            voc257.ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
            257, 1.0,
            out5.view(np.float32).ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
        )
        olib.orig_destroy(ptr)
        assert rc == 0
        assert np.array_equal(res.mix_out, out5), f'{label} mix_out drifted from unmodified scene_engine.c'
        assert res.checks['rel_err_sources'] < 5e-7, (label, res.checks)

    # 1b. Native129 with duplicated nearest-coarse rows vs unmodified C coarse257 (rear mbin untouched)
    # Build piecewise-constant rows on the 512-point grid below 6 kHz (coarse bins 0..63), zero above.
    coarse_dup = np.zeros((T // 2, 3, 257), dtype=np.float32)
    coarse_dup[:, :, :64] = voc257[:, :, :64]
    # Exact round-half-even mapping mbin[k] = round_half_even(k / 2.0): k=0..126 maps into coarse 0..63
    mbin_129 = np.rint(np.arange(129, dtype=np.float64) / 2.0).astype(np.int64)
    native_dup = np.zeros((T // 2, 3, 129), dtype=np.float32)
    native_dup[:, :, :127] = coarse_dup[:, :, mbin_129[:127]]
    for label, kw in [('normal_dup', {}), ('intense_dup', _intense_like_kwargs())]:
        res_nat = fr.run(lib, v, o, elig, prot, native_dup, **kw)
        cfg = fr.default_config(lib, **kw.get('cfg_overrides', {}))
        ptr = olib.orig_create(
            ctypes.byref(cfg),
            kw.get('front_side_keep', 0.0),
            kw.get('place_commit', 0.0),
            kw.get('amb_uncold', 0.0),
            1.0, 1.0, 1, 30.0,
        )
        assert ptr
        out5 = np.empty((T, 5, BINS), dtype=np.complex64)
        rc = olib.orig_run(
            ptr, T,
            mix.view(np.float32).ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
            elig.ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
            prot.ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
            coarse_dup.ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
            257, 1.0,
            out5.view(np.float32).ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
        )
        olib.orig_destroy(ptr)
        assert rc == 0
        assert np.array_equal(res_nat.mix_out, out5), f'{label} native129 duplicated-coarse parity failed'
        assert res_nat.checks['rel_err_sources'] < 5e-7, (label, res_nat.checks)

    # 1c. Native129 centre-only parity against centre_replay.py
    voc129 = rng.uniform(0, 1, (T // 2, 3, 129)).astype(np.float32)
    voc129[:, 2] = voc129[:, :2].sum(1) + 0.4
    for gate in (False, True):
        c_out, c_wg, c_trace = cr.run(clib, mix, voc129, gate=gate)
        res = fr.run(
            lib, v, o, None, None, voc129,
            cfg_overrides=dict(
                alpha=0.0,
                inst_alpha=0.0,
                ambient_gain=0.0,
                ambient_gain_lowmid=0.0,
                surround=0.0,
                air_db=-200.0,
                bleed_cancel=0.0,
                wide_pair=0,
            ),
            gate_on=gate,
            centre_frac=1.0,
        )
        # With all rear layers zeroed, output_quad produces zero subL/subR/rearL/rearR
        assert np.max(np.abs(res.mix_out[:, 2:4])) == 0.0
        assert np.array_equal(res.diag['w'], c_wg[:, 0])
        assert np.array_equal(res.diag['g'], c_wg[:, 1])
        f_front_l = mix[:, 0] - res.mix_out[:, 0]
        f_front_r = mix[:, 1] - res.mix_out[:, 1]
        assert np.array_equal(f_front_l, c_out[:, 0]), f'frontL mismatch (gate={gate})'
        assert np.array_equal(f_front_r, c_out[:, 1]), f'frontR mismatch (gate={gate})'
        assert np.array_equal(res.mix_out[:, 4], c_out[:, 2]), f'ctrX mismatch (gate={gate})'
        assert np.array_equal(res.diag['voc_band'], c_trace[:, 1])

    print('PASS test_original_c_parity (bit-exact vs unmodified scene_engine.c and centre_replay.py)')


def test_clipping_branches_and_capture(lib):
    """Force unmix scl < 1 and front_side_keep s_scl < 1, r_rat < 1."""
    rng = np.random.default_rng(202)
    T = 360  # > 1.5s @ 48kHz/256 so clusters actually admit a place
    v = np.zeros((T, 2, BINS), dtype=np.complex64)
    o = np.zeros((T, 2, BINS), dtype=np.complex64)

    # First 300 frames: Band A (bins 16..50) has moderate pan (|det| < 0.5 so scl can clip),
    # Band B (bins 55..90) has stronger pan (|pc| > 0.9 so det = -1, scl = 1, frac > 1 - front_side_keep),
    # and centred vocal sits in bins 12..16 so both bands get full place membership.
    ph_o = np.exp(1j * rng.uniform(-np.pi, np.pi, (T, BINS))).astype(np.complex64)
    ph_v = np.exp(1j * rng.uniform(-np.pi, np.pi, (T, BINS))).astype(np.complex64)
    o[:300, 0, 16:50] = 0.45 * ph_o[:300, 16:50]
    o[:300, 1, 16:50] = 0.70 * ph_o[:300, 16:50]
    o[:300, 0, 55:90] = 0.15 * ph_o[:300, 55:90]
    o[:300, 1, 55:90] = 0.85 * ph_o[:300, 55:90]
    v[:300, 0, 12:16] = 0.35 * ph_v[:300, 12:16]
    v[:300, 1, 12:16] = 0.35 * ph_v[:300, 12:16]

    # Burst frames (300..360):
    # Band A gets anti-phase O + centred V -> triggers unmix energy bound scl < 1.
    # Band B gets side O + overlapping centred V -> triggers front_side_keep s_scl < 1, r_rat < 1.
    burst = slice(300, 360)
    o[burst, 0, 16:50] = 1.2 * ph_o[burst, 16:50]
    o[burst, 1, 16:50] = -1.2 * ph_o[burst, 16:50]
    v[burst, 0, 16:50] = 0.8 * ph_v[burst, 16:50]
    v[burst, 1, 16:50] = 0.8 * ph_v[burst, 16:50]
    o[burst, 0, 55:90] = -0.3 * ph_o[burst, 55:90]
    o[burst, 1, 55:90] = 0.3 * ph_o[burst, 55:90]
    v[burst, 0, 55:90] = 1.0 * ph_v[burst, 55:90]
    v[burst, 1, 55:90] = 1.0 * ph_v[burst, 55:90]

    controls = (T + 1) // 2
    elig = np.full((controls, 257), 0.75, dtype=np.float32)
    prot = np.full((controls, 257), 0.15, dtype=np.float32)
    voc129 = np.zeros((controls, 3, 129), dtype=np.float32)
    voc129[:, 0, 10:70] = 0.8
    voc129[:, 1, 10:70] = 0.1
    voc129[:, 2, 10:70] = 0.9

    kw = _intense_like_kwargs()
    kw['cfg_overrides']['front_keep_db'] = 0.0  # keep cold=1 so frac easily crosses 1 - front_side_keep
    res = fr.run(lib, v, o, elig, prot, voc129, **kw)
    assert res.checks['finite']
    cc = res.checks['capture_counts']
    assert cc['unmix_bins'] == T * BINS and cc['side_keep_bins'] == T * BINS
    assert cc['scl_clip'] > 0 and cc['scl_clip'] == int(np.sum(res.diag['scl'] < 1.0))
    assert cc['s_scl_clip'] > 0 and cc['s_scl_clip'] == int(np.sum(res.diag['s_scl'] < 1.0))
    assert cc['r_rat_clip'] > 0 and cc['r_rat_clip'] == int(np.sum(res.diag['r_rat'] < 1.0))
    min_scl = float(np.min(res.diag['scl']))
    min_sscl = float(np.min(res.diag['s_scl']))
    min_rrat = float(np.min(res.diag['r_rat']))
    assert min_scl < 0.95, f'Expected unmix scl clipping (<0.95), got min={min_scl}'
    assert min_sscl < 0.95, f'Expected front_side_keep s_scl clipping (<0.95), got min={min_sscl}'
    assert min_rrat < 0.95, f'Expected front_side_keep r_rat clipping (<0.95), got min={min_rrat}'
    assert res.checks['rel_err_sources'] < 5e-7, res.checks
    assert res.checks['rel_err_mix'] < 5e-7, res.checks
    assert res.checks['front_rel_sources'] < 5e-7, res.checks

    # Direct mix-vs-zero replay sanity check
    mix = np.ascontiguousarray(v + o, dtype=np.complex64)
    res_mz = fr.run(lib, mix, np.zeros_like(mix), elig, prot, voc129, **kw)
    assert np.array_equal(res_mz.mix_out, res.mix_out)
    assert np.max(np.abs(res_mz.o_out)) == 0.0
    assert float(np.max(np.abs(res_mz.v_out - res_mz.mix_out))) < 5e-7

    print(
        f'PASS test_clipping_branches_and_capture: min(scl)={min_scl:.4f} (cnt={cc["scl_clip"]}), '
        f'min(s_scl)={min_sscl:.4f} (cnt={cc["s_scl_clip"]}), '
        f'min(r_rat)={min_rrat:.4f} (cnt={cc["r_rat_clip"]}), '
        f'rel_err_sources={res.checks["rel_err_sources"]:.3e}'
    )


def test_toggles_and_topologies(lib):
    """Test Normal/Intense, unmix, cluster, gate transitions, masks, anchor, bleed, sources."""
    rng = np.random.default_rng(303)
    T = 120
    controls = (T + 1) // 2
    v = _rand_cpx(rng, (T, 2, BINS), scale=0.5)
    o = _rand_cpx(rng, (T, 2, BINS), scale=0.5)
    elig = rng.uniform(0, 1, (controls, 257)).astype(np.float32)
    prot = rng.uniform(0, 1, (controls, 257)).astype(np.float32)
    voc129 = rng.uniform(0, 1, (controls, 3, 129)).astype(np.float32)
    voc129[:, 2] = voc129[:, :2].sum(1) + 0.3
    voc257 = rng.uniform(0, 1, (controls, 3, 257)).astype(np.float32)
    voc257[:, 2] = voc257[:, :2].sum(1) + 0.3

    cases = [
        ('defaults_native129', dict(rear_elig=elig, rear_prot=prot, vocal_rows=voc129)),
        ('defaults_coarse257', dict(rear_elig=elig, rear_prot=prot, vocal_rows=voc257)),
        ('defaults_no_vocal', dict(rear_elig=elig, rear_prot=prot, vocal_rows=None)),
        ('defaults_no_rear_mask', dict(rear_elig=None, rear_prot=None, vocal_rows=voc129)),
        ('elig_only', dict(rear_elig=elig, rear_prot=None, vocal_rows=voc129)),
        ('prot_only', dict(rear_elig=None, rear_prot=prot, vocal_rows=voc129)),
        ('unmix_off', dict(rear_elig=elig, rear_prot=prot, vocal_rows=voc129, cfg_overrides=dict(unmix=0))),
        ('cluster_off', dict(rear_elig=elig, rear_prot=prot, vocal_rows=voc129, cfg_overrides=dict(cluster=0, unmix=0))),
        ('gate_off', dict(rear_elig=elig, rear_prot=prot, vocal_rows=voc129, gate_on=False)),
        ('energy_conserving_off', dict(rear_elig=elig, rear_prot=prot, vocal_rows=voc129, cfg_overrides=dict(energy_conserving=0))),
        ('bleed_zero_offset', dict(rear_elig=elig, rear_prot=prot, vocal_rows=voc129, cfg_overrides=dict(bleed_cancel=0.2, bleed_cancel_offset_ms=0.0))),
        ('bleed_delayed_excluded', dict(rear_elig=elig, rear_prot=prot, vocal_rows=voc129, cfg_overrides=dict(bleed_cancel=0.2, bleed_cancel_offset_ms=5.0))),
        ('long_mask_thresh_duckobj', dict(
            rear_elig=elig, rear_prot=prot, vocal_rows=voc129,
            cfg_overrides=dict(inst_thresh=0.1, inst_long_tau_s=1.0, duck_obj_ratio=2.5, inst_gamma=1.4, inst_gamma_lo=1.8),
        )),
        ('vocal_attack_5ms_half_frac', dict(
            rear_elig=elig, rear_prot=prot, vocal_rows=voc129,
            centre_frac=0.5, vocal_attack_ms=5.0, centre_scale=0.8, tx_scale=0.7,
        )),
        ('intense_native129', dict(rear_elig=elig, rear_prot=prot, vocal_rows=voc129, **_intense_like_kwargs())),
    ]

    max_rel = 0.0
    for name, kwargs in cases:
        res = fr.run(lib, v, o, **kwargs)
        assert res.checks['finite'], name
        assert res.checks['rel_err_sources'] < 5e-7, (name, res.checks)
        assert res.checks['front_rel_sources'] < 5e-7, (name, res.checks)
        max_rel = max(max_rel, res.checks['rel_err_sources'])
        if kwargs.get('vocal_rows') is voc129:
            # native129 zero-extends above 6 kHz (bins >= 129)
            assert np.max(np.abs(res.diag['w'][:, 129:])) == 0.0, name
            assert np.max(np.abs(res.diag['g'][:, 129:])) == 0.0, name
            assert np.max(np.abs(res.mix_out[:, 4, 129:])) == 0.0, name
            # rear above 6 kHz remains active
            assert np.max(np.abs(res.mix_out[:, 2:4, 130:])) > 0.0, name
        if kwargs.get('vocal_rows') is None:
            assert np.max(np.abs(res.mix_out[:, 4])) == 0.0, name

    # Anchor activation check (front_keep_db > 0 on heavy off-centre mix reduces anchor < 1)
    v_zero = np.zeros((500, 2, BINS), dtype=np.complex64)
    o_pan = np.zeros((500, 2, BINS), dtype=np.complex64)
    ph = np.exp(1j * rng.uniform(-np.pi, np.pi, (500, BINS))).astype(np.complex64)
    o_pan[:, 0, 20:100] = 0.1 * ph[:, 20:100]
    o_pan[:, 1, 20:100] = 1.0 * ph[:, 20:100]
    res_anc = fr.run(
        lib, v_zero, o_pan, None, None, None,
        cfg_overrides=dict(front_keep_db=1.5, alpha=1.0),
    )
    assert float(np.min(res_anc.diag['anchor'])) < 0.99, res_anc.diag['anchor'][-1]
    assert np.max(np.abs(res_anc.v_out)) == 0.0
    assert res_anc.checks['rel_err_sources'] < 5e-7

    # Section gate shut & reopen transition across 1600 frames
    Tg = 1600
    cg = Tg // 2
    vg = _rand_cpx(rng, (Tg, 2, BINS), scale=0.3)
    og = _rand_cpx(rng, (Tg, 2, BINS), scale=0.3)
    # Make L==R mid-band power steady
    vg[:, 1] = vg[:, 0]
    og[:, 1] = og[:, 0]
    voc_g = np.zeros((cg, 3, 129), dtype=np.float32)
    # First 650 frames (~3.47 s): other dominates and ownership sum > 1.35 -> gate shuts
    voc_g[:325, 0, 10:120] = 0.25
    voc_g[:325, 1, 10:120] = 0.85
    voc_g[:325, 2, 10:120] = 1.70
    # Next 950 frames (~5.07 s): vocal dominates -> e_dif > 0.05 for > 3.0 s -> gate reopens
    voc_g[325:, 0, 10:120] = 0.90
    voc_g[325:, 1, 10:120] = 0.10
    voc_g[325:, 2, 10:120] = 1.05
    res_gate = fr.run(lib, vg, og, None, None, voc_g, gate_on=True)
    assert np.any(res_gate.diag['gate_state'] == 0), 'Gate failed to shut during guitar-wall phase'
    assert res_gate.diag['gate_state'][-1] == 1, 'Gate failed to reopen during vocal phase'
    assert res_gate.checks['rel_err_sources'] < 5e-7

    # Anti-phase + side-only exclusion on centre & cluster
    Ta = 40
    v_side = np.zeros((Ta, 2, BINS), dtype=np.complex64)
    o_anti = np.zeros((Ta, 2, BINS), dtype=np.complex64)
    s_tok = _rand_cpx(rng, (Ta, BINS))
    v_side[:, 0] = s_tok  # hard left V
    o_anti[:, 0] = s_tok
    o_anti[:, 1] = -s_tok  # anti-phase O
    res_anti = fr.run(
        lib, v_side, o_anti,
        np.ones((Ta // 2, 257), np.float32),
        np.zeros((Ta // 2, 257), np.float32),
        np.ones((Ta // 2, 3, 129), np.float32),
        **_intense_like_kwargs(),
    )
    assert res_anti.checks['rel_err_sources'] < 5e-7

    print(f'PASS test_toggles_and_topologies (15 config modes + anchor + gate shut/reopen + anti-phase; max rel_err={max_rel:.3e})')


def test_persistent_chunks_and_repeatability(lib):
    """Multi-chunk persistent state (even and odd boundaries) + bit-exact repeat + cancellation."""
    rng = np.random.default_rng(404)
    T = 100
    controls = T // 2
    v = _rand_cpx(rng, (T, 2, BINS), scale=0.6)
    o = _rand_cpx(rng, (T, 2, BINS), scale=0.6)
    elig = rng.uniform(0, 1, (controls, 257)).astype(np.float32)
    prot = rng.uniform(0, 1, (controls, 257)).astype(np.float32)
    voc129 = rng.uniform(0, 1, (controls, 3, 129)).astype(np.float32)
    voc129[:, 2] = voc129[:, :2].sum(1) + 0.4

    kw = _intense_like_kwargs()
    full_a = fr.run(lib, v, o, elig, prot, voc129, **kw)
    full_b = fr.run(lib, v, o, elig, prot, voc129, **kw)
    assert np.array_equal(full_a.mix_out, full_b.mix_out)
    assert np.array_equal(full_a.v_out, full_b.v_out)
    assert np.array_equal(full_a.o_out, full_b.o_out)

    # Split at odd frame boundaries: [0..35), [35..77), [77..100)
    splits = [(0, 35), (35, 77), (77, 100)]
    chunks_mix, chunks_v, chunks_o = [], [], []
    with fr.FrameReplaySession(lib, **kw) as sess:
        for a, b in splits:
            c0, c1 = a // 2, (b - 1) // 2 + 1
            r = sess.step(v[a:b], o[a:b], elig[c0:c1], prot[c0:c1], voc129[c0:c1])
            chunks_mix.append(r.mix_out)
            chunks_v.append(r.v_out)
            chunks_o.append(r.o_out)
        assert sess.t_next == T
    assert np.array_equal(np.concatenate(chunks_mix, axis=0), full_a.mix_out)
    assert np.array_equal(np.concatenate(chunks_v, axis=0), full_a.v_out)
    assert np.array_equal(np.concatenate(chunks_o, axis=0), full_a.o_out)

    # Mid-stream centre_on True -> False must report effective zero ctrX (not stale state->ctrX)
    with fr.FrameReplaySession(lib, **kw) as sess_c:
        r_on = sess_c.step(v[:20], o[:20], elig[:10], prot[:10], voc129[:10])
        assert np.max(np.abs(r_on.mix_out[:, 4])) > 0.0
        assert np.all(r_on.diag['centre_on'] == 1)
        r_off = sess_c.step(v[20:40], o[20:40], elig[10:20], prot[10:20], None)
        assert np.all(r_off.diag['centre_on'] == 0)
        assert np.max(np.abs(r_off.mix_out[:, 4])) == 0.0
        assert np.max(np.abs(r_off.v_out[:, 4])) == 0.0
        assert np.max(np.abs(r_off.o_out[:, 4])) == 0.0
        assert r_off.checks['rel_err_sources'] < 5e-7
    res_cf0 = fr.run(lib, v[:20], o[:20], elig[:10], prot[:10], voc129[:10], centre_frac=0.0)
    assert np.all(res_cf0.diag['centre_on'] == 0) and np.max(np.abs(res_cf0.mix_out[:, 4])) == 0.0

    # Heavy V/O cancellation numerical floor check
    Tc = 24
    base = _rand_cpx(rng, (Tc, 2, BINS), scale=50.0)
    eps = _rand_cpx(rng, (Tc, 2, BINS), scale=1e-3)
    v_cancel = np.ascontiguousarray(base + eps, dtype=np.complex64)
    o_cancel = np.ascontiguousarray(-base, dtype=np.complex64)
    res_cancel = fr.run(lib, v_cancel, o_cancel, elig[:Tc // 2], prot[:Tc // 2], voc129[:Tc // 2], **kw)
    assert res_cancel.checks['finite']
    assert res_cancel.checks['rel_err_sources'] < 5e-7, res_cancel.checks

    # T=0 empty check and invalid config check
    res_empty = fr.run(lib, v[:0], o[:0])
    assert res_empty.mix_out.shape == (0, 5, BINS) and res_empty.checks['finite']
    try:
        fr.run(lib, v[:4], o[:4], cfg_overrides=dict(cluster=0, unmix=1))
        raise AssertionError('Expected RuntimeError for cluster=0, unmix=1')
    except RuntimeError:
        pass

    print(
        f'PASS test_persistent_chunks_and_repeatability: odd-chunk bit-exact parity, '
        f'same-arm bit-exact repeat, heavy-cancel rel_err_sources={res_cancel.checks["rel_err_sources"]:.3e}'
    )



def test_used_control_diagnostics(lib):
    """Current weights must use captured pre-update gate, including odd chunks."""
    T=800
    v=np.zeros((T,2,BINS),np.complex64);o=np.zeros_like(v)
    v[:,:,20]=1.;o[:,:,20]=.3
    rows=np.empty((T//2,3,129),np.float32)
    rows[:,0]=.25;rows[:,1]=.85;rows[:,2]=1.7
    on=fr.run(lib,v,o,vocal_rows=rows,gate_on=True)
    off=fr.run(lib,v,o,vocal_rows=rows,gate_on=False)
    expected=off.diag['w'][:,20]*on.diag['gate_g_used']
    np.testing.assert_allclose(on.diag['w'][:,20],expected,rtol=2e-7,atol=1e-9)
    # This fixture must expose the erroneous post-state interpretation.
    wrong=off.diag['w'][:,20]*on.diag['gate_g']
    assert np.max(abs(on.diag['w'][:,20]-wrong))>1e-4
    traces=[]
    with fr.FrameReplaySession(lib,gate_on=True) as session:
        for a,b in ((0,35),(35,577),(577,T)):
            c0,c1=a//2,(b-1)//2+1
            r=session.step(v[a:b],o[a:b],vocal_rows=rows[c0:c1])
            traces.append(r.diag['gate_g_used'])
    joined=np.concatenate(traces)
    assert np.array_equal(joined,on.diag['gate_g_used'])
    assert np.mean(joined>.99)==np.mean(on.diag['gate_g_used']>.99)
    np.testing.assert_array_equal(on.diag['anchor_used'][0],np.ones(3,np.float32))
    print('PASS used-control diagnostics: current gate weights and odd-chunk traces')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--source', default=str(THIS_DIR.parents[1] / 'hook/audio'))
    args = p.parse_args()
    source = Path(args.source).resolve()

    with tempfile.TemporaryDirectory(prefix='test_frame_replay_') as tmpdir:
        tmp = Path(tmpdir)
        lib = fr.build(source, tmp / 'frame')
        test_original_c_parity(lib, source, tmp)
        test_clipping_branches_and_capture(lib)
        test_toggles_and_topologies(lib)
        test_persistent_chunks_and_repeatability(lib)
        test_used_control_diagnostics(lib)
    print('ALL FRAME REPLAY TESTS PASS')


if __name__ == '__main__':
    main()
