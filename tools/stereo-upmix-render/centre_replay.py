#!/usr/bin/env python3
"""Isolate the actual C centre-transfer block under mixture-derived control.

This is a SUBSYSTEM experiment: its input is the original stereo spectrum,
with upstream rear subtraction bypassed and centre_scale=1. It excludes rear,
anchor, downstream guards/limiters, live amp and cabin. Native rows are injected
offline, not a production export. Capture w/g directly in centre_vocal, then
apply that SAME operator to true vocal/residual spectra. Never infer Y/M.
"""
import ctypes
import hashlib
import json
from pathlib import Path
import subprocess
import sys

import numpy as np

WRAPPER = r'''
#include <stdlib.h>
/* Frames are contiguous [frame,channel,513,complex_re_im]. Rows are
 * [control,vocal/other/ownership,129]; two consecutive hops share one row. */
int centre_replay(int frames, const scene_cpx *x, const float *rows, int gate,
                  scene_cpx *out, float *wg, float *trace)
{
    struct scene_state *s = calloc(1, sizeof *s);
    struct scene_config cfg;
    int t, k;
    if (!s) return -2;
    scene_config_defaults(&cfg);
    if (scene_engine_init(s, &cfg)) { free(s); return -1; }
    s->have_voc = 1; s->centre_frac = 1.0f; s->gate_on = gate;
    for (k = 0; k < 513; k++) s->mbin[k] = k;
    for (t = 0; t < frames; t++) {
        const scene_cpx *L = x + t*1026, *R = L+513;
        const float *row = rows+(t/2)*3*129;
        scene_cpx *Y = out+t*1539;
        scene_v4 bmax = v4_s(1e-12f);
        for (k = 0; k < 513; k++) {
            s->voc_row[k] = k < 129 ? row[k] : 0.0f;
            s->oth_row[k] = k < 129 ? row[129+k] : 0.0f;
            s->own_row[k] = k < 129 ? row[258+k] : 0.0f;
        }
        for (k = 0; k+4 <= 513; k+=4) stats_quad(s, L, R, k, 4, t==0, &bmax);
        if (k < 513) stats_quad(s, L, R, k, 513-k, t==0, &bmax);
        memset(s->subL, 0, sizeof s->subL);
        memset(s->subR, 0, sizeof s->subR);
        captured_w = wg+t*1026; captured_g = captured_w+513;
        trace[t*3] = s->gate_g;
        centre_vocal(s, L, R);
        trace[t*3+1] = s->voc_band; trace[t*3+2] = s->e_dif;
        for (k=0;k<513;k++) {
            Y[k].re = L[k].re-s->subL[k].re; Y[k].im = L[k].im-s->subL[k].im;
            Y[513+k].re = R[k].re-s->subR[k].re; Y[513+k].im = R[k].im-s->subR[k].im;
            Y[1026+k] = s->ctrX[k];
        }
    }
    free(s); return 0;
}
'''


def build(source, out):
    source, out = Path(source).resolve(), Path(out).resolve()
    out.mkdir(parents=True, exist_ok=True)
    text = (source/'scene_engine.c').read_text()
    needle = 'g = sqrtf(2.0f * w * (2.0f - w));'
    assert text.count(needle) == 1
    text = ('static float *captured_w, *captured_g;\n'+text.replace(needle, needle+'\n        captured_w[k] = w; captured_g[k] = g;')+WRAPPER)
    generated = out/'centre_replay_generated.c'
    generated.write_text(text)
    library = out/('centre_replay.dylib' if sys.platform == 'darwin' else 'centre_replay.so')
    subprocess.run(['cc', '-O2', '-std=gnu99', '-ffp-contract=off', '-fPIC', '-shared',
                    '-I'+str(source), str(generated), str(source/'scene_engine_math.c'),
                    str(source/'scene_clusters.c'), '-lm', '-o', str(library)], check=True)
    (out/'source_hashes.json').write_text(json.dumps({str(p.name): hashlib.sha256(p.read_bytes()).hexdigest()
        for p in [source/'scene_engine.c', source/'scene_engine.h', source/'scene_engine_math.c',
                  source/'scene_clusters.c', source/'scene_clusters.h', source/'scene_simd.h',
                  source/'scene_fft.h', Path(__file__), generated]}, indent=2)+'\n')
    lib = ctypes.CDLL(str(library))
    array = np.ctypeslib.ndpointer(dtype=np.float32, flags='C_CONTIGUOUS')
    lib.centre_replay.argtypes = [ctypes.c_int, array, array, ctypes.c_int, array, array, array]
    lib.centre_replay.restype = ctypes.c_int
    return lib


def run(lib, spectrum, rows, gate=True):
    spectrum = np.ascontiguousarray(spectrum, dtype=np.complex64)
    rows = np.ascontiguousarray(rows, dtype=np.float32)
    assert spectrum.ndim == 3 and spectrum.shape[1:] == (2, 513)
    assert rows.shape == ((len(spectrum)+1)//2, 3, 129)
    out = np.empty((len(spectrum), 3, 513), dtype=np.complex64)
    wg, trace = np.empty((len(spectrum), 2, 513), np.float32), np.empty((len(spectrum), 3), np.float32)
    assert lib.centre_replay(len(spectrum), spectrum.view(np.float32), rows, int(gate), out.view(np.float32), wg, trace) == 0
    assert np.isfinite(out).all() and np.isfinite(wg).all()
    return out, wg, trace


def replay(spectrum, wg):
    """Apply captured real matrix to a source; controllers are never rerun."""
    spectrum = np.asarray(spectrum)
    mid = .5*(spectrum[:, 0]+spectrum[:, 1])
    moved, centre = wg[:, 0]*mid, wg[:, 1]*mid
    return np.stack((spectrum[:, 0]-moved, spectrum[:, 1]-moved, centre), axis=1)


def istft(spectrum):
    """Sine-window hop256 OLA; input frame0 starts at source sample -256."""
    spectrum = np.asarray(spectrum)
    frames = np.fft.irfft(spectrum, n=1024, axis=-1)
    window = np.sin(np.pi*(np.arange(1024)+.5)/1024)
    total = 256*(len(frames)-1)+1024
    signal, norm = np.zeros((total, spectrum.shape[1])), np.zeros(total)
    for i, frame in enumerate(frames):
        sl = slice(i*256, i*256+1024)
        signal[sl] += (frame*window).T
        norm[sl] += window**2
    signal /= np.maximum(norm[:, None], 1e-12)
    # The last hop lacks future OLA support, even though algebra reconstructs it.
    return signal[256:len(frames)*256]


def self_test(lib):
    rng = np.random.default_rng(71)
    v, other = (rng.normal(size=(80, 2, 513, 2)).astype(np.float32).view(np.complex64)[..., 0] for _ in range(2))
    mix = v+other
    rows = rng.uniform(0, 1, (40, 3, 129)).astype(np.float32)
    rows[:, 2] = rows[:, :2].sum(1)+.4
    for gate in (False, True):
        actual, wg, _ = run(lib, mix, rows, gate)
        recombined = replay(v, wg)+replay(other, wg)
        scale = max(float(np.max(np.abs(actual))), 1e-12)
        error = float(np.max(np.abs(actual-recombined)))/scale
        assert error < 3e-7, error
        # Identical-arm C invocation must reproduce every bit.
        again, wg2, _ = run(lib, mix, rows, gate)
        assert np.array_equal(actual, again) and np.array_equal(wg, wg2)
    # Exact centred and hard-left probes check the conditional matrix itself.
    centred = np.repeat(mix[:, :1], 2, axis=1)
    actual, wg, _ = run(lib, centred, np.ones_like(rows), False)
    assert np.allclose(np.sum(abs(actual)**2, axis=1), np.sum(abs(centred)**2, axis=1), rtol=5e-7, atol=1e-5)
    left = mix.copy(); left[:, 1] = 0
    actual, wg, _ = run(lib, left, np.ones_like(rows), False)
    assert np.count_nonzero(actual[:, 2]) == 0
    print('PASS actual C centre capture: source reconstruction, identical-arm bits, centred energy and hard-left exclusion')


if __name__ == '__main__':
    import argparse
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--source', default=str(Path(__file__).resolve().parents[2]/'hook/audio'))
    p.add_argument('--build', required=True)
    a = p.parse_args()
    self_test(build(a.source, a.build))
