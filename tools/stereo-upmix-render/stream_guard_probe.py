#!/usr/bin/env python3
"""Private ORIGINAL full-stream mixture guard diagnostic; no source attribution.

Fresh --out only. Shipped synchronous mask classifier, unity programme gain,
30 ms vocal attack, no input scaling. kInputMatrix is the guard's magnitude
bound, NOT a coherent speaker/ear rendering. No native-NN or car-build claim.
"""
import argparse
import ctypes as C
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys

import numpy as np

ROOT = Path(__file__).resolve().parents[2]
SOURCES = ['stereo_upmix.c', 'scene_engine.c', 'scene_engine_math.c',
           'scene_clusters.c', 'scene_mask.c', 'scene_voc.c', 'scene_mask_worker.c']
FIELDS = ([f'pre_{c}' for c in ('L', 'R', 'C', 'LFE', 'Ls', 'Rs')] +
          [f'held_before_{i}' for i in range(5)] +
          [f'held_after_{i}' for i in range(5)] +
          ['programme_gain', 'tx_scale', 'centre_scale', 'centre_quiet_s',
           'wet', 'rear_dynamic_gain', 'new_linked_gain', 'new_linked_bus',
           'new_rear_gain', 'new_spill_fraction'])
WIDTH = len(FIELDS)
PREFIX = r'''
#include <stdlib.h>
static float *probe_trace, *probe_rows;
static size_t probe_n, probe_nr;
static float *probe_rec;
'''
WRAPPER = r'''
struct probe_handle { struct spa_stereo_upmix state; struct scene_mask_weights weights; };
void *probe_create(const void *blob, size_t bytes, int level, int lfe, int vehicle, int lookahead) {
    struct probe_handle *h = calloc(1, sizeof *h);
    struct spa_stereo_upmix_config cfg;
    if (!h || bytes != sizeof h->weights) { free(h); return NULL; }
    memcpy(&h->weights, blob, bytes);
    spa_stereo_upmix_default_config(&cfg);
    cfg.backend = SPA_STEREO_UPMIX_SCENE; cfg.level = level;
    spa_stereo_upmix_config_set_lfe(&cfg, lfe);
    if (vehicle) spa_stereo_upmix_config_set_vehicle_scene(&cfg);
    spa_stereo_upmix_config_set_scene_lookahead(&cfg, lookahead);
    spa_stereo_upmix_config_set_scene_mask_blob(&cfg, &h->weights, bytes);
    if (!cfg.scene_mask_blob || spa_stereo_upmix_init(&h->state, &cfg)) { free(h); return NULL; }
    scene_engine_set_vocal_attack_ms(&h->state._runtime._scene, 30.0f);
    return h;
}
void probe_free(void *p) { free(p); }
int probe_reset(void *p) {
    struct probe_handle *h = p;
    int rc = spa_stereo_upmix_reset(&h->state);
    scene_engine_set_vocal_attack_ms(&h->state._runtime._scene, 30.0f);
    return rc;
}
int probe_latency(void *p) { return spa_stereo_upmix_scene_latency_frames(&((struct probe_handle *)p)->state.config); }
int probe_process(void *p, const float *x, size_t n, float *y, const float *gain,
                  float *trace, float *rows, size_t *counts) {
    probe_trace = trace; probe_rows = rows; probe_n = probe_nr = 0; probe_rec = NULL;
    int rc = spa_stereo_upmix_process_gain_f32(&((struct probe_handle *)p)->state, x, n, y, n, gain);
    counts[0] = probe_n; counts[1] = probe_nr;
    probe_trace = probe_rows = probe_rec = NULL;
    return rc;
}
'''


def replace_once(text, old, new):
    if text.count(old) != 1:
        raise ValueError(f'Source anchor is not unique: {old[:90]!r}')
    return text.replace(old, new)


def instrument(text):
    # Guard observations are at the actual F32 algorithm call. No DSP reimplementation.
    old = '''            float *output = (float *)pcm6 + frame * channels;
            spa_upmix_cabin_guard(o, state->config.lfe_enabled,
                                  sub_lr, rt->_guard_reduction, 0);'''
    new = '''            float *output = (float *)pcm6 + frame * channels;
            probe_rec = probe_trace + 26 * probe_n++;
            memcpy(probe_rec, o, 6*sizeof(float));
            memcpy(probe_rec+6, rt->_guard_reduction, 5*sizeof(float));
            probe_rec[16]=g_frame; probe_rec[17]=rt->_scene.tx_scale;
            probe_rec[18]=rt->_scene.centre_scale; probe_rec[19]=rt->_centre_quiet;
            probe_rec[20]=state->_wet; probe_rec[21]=rt->_dyn_gain;
            probe_rec[22]=1; probe_rec[23]=-1; probe_rec[24]=1; probe_rec[25]=0;
            spa_upmix_cabin_guard(o, state->config.lfe_enabled,
                                  sub_lr, rt->_guard_reduction, 0);
            memcpy(probe_rec+11, rt->_guard_reduction, 5*sizeof(float));
            probe_rec = NULL;'''
    text = replace_once(text, old, new)
    old = '        float gain = (kCabinSampleLimit - 8.0f) / peak;'
    text = replace_once(text, old, old + '\n        if (probe_rec) { probe_rec[22]=gain; probe_rec[23]=(float)bind; }')
    old = '        rear_gain = 1.0f - kCabinRearShare * (1.0f - rear_gain);'
    text = replace_once(text, old, old + '\n        if (probe_rec) probe_rec[24]=rear_gain;')
    old = '                        const float spill = kCabinCentreSpillGain * ds * c;'
    text = replace_once(text, old, old + '\n                        if (probe_rec) probe_rec[25]=ds;')
    # Capture installed rows and exact input-sample boundary; priming is zero rows.
    old = '            spa_scene_mask_boundary(state, &elig, &prot);'
    new = old + r'''
            {
                float *r = probe_rows + 1287 * probe_nr++;
                r[0] = (float)rt->_scene_pushed; r[1] = elig ? 1.0f : 0.0f;
                if (elig) {
                    memcpy(r+2, elig, 257*sizeof(float));
                    memcpy(r+259, prot, 257*sizeof(float));
                    memcpy(r+516, rt->_scene_mask.post[0], 257*sizeof(float));
                    memcpy(r+773, rt->_scene_voc_other, 257*sizeof(float));
                    memcpy(r+1030, rt->_scene_voc_own, 257*sizeof(float));
                }
            }'''
    return replace_once(text, old, new)


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def build(out, source=ROOT/'hook/audio', model=ROOT/'models/scene-masknet-v2/scene_masknet_v2.bin'):
    out, source, model = Path(out).resolve(), Path(source).resolve(), Path(model).resolve()
    out.mkdir(parents=True, exist_ok=False)
    src = out/'source'; src.mkdir()
    originals = [source/s for s in SOURCES] + sorted(source.glob('*.h'))
    for p in originals:
        shutil.copy2(p, src/p.name)
    shutil.copy2(model, out/'model.bin')
    manifest = {'original': {str(p): sha(p) for p in originals}, 'model': {str(model): sha(model)},
                'tool': {str(Path(__file__).resolve()): sha(__file__)}, 'commands': [],
                'fields': FIELDS, 'row_layout': 'pushed,valid,elig257,prot257,voc257,other257,own257',
                'scope': 'mixture only; guard magnitude matrix is not coherent acoustic rendering'}
    original = (src/'stereo_upmix.c').read_text()
    scene = (src/'scene_engine.c').read_text()
    law = 'g = sqrtf(2.0f * w * (2.0f - w));'
    linear = replace_once(scene, law, 'g = 1.4142135623730951f * w;')
    for arm in ('original', 'current', 'linear'):
        folder = out/arm; folder.mkdir()
        c = folder/'stereo_upmix_generated.c'
        c.write_text(PREFIX + (original if arm == 'original' else instrument(original)) + WRAPPER)
        eng = folder/'scene_engine_generated.c'; eng.write_text(linear if arm == 'linear' else scene)
        lib = folder/'probe.so'
        cmd = ['cc', '-O2', '-std=gnu99', '-ffp-contract=off', '-fPIC', '-shared', '-I'+str(src),
               str(c), str(eng)] + [str(src/s) for s in SOURCES[2:]] + ['-lm', '-lpthread', '-o', str(lib)]
        subprocess.run(cmd, check=True, capture_output=True)
        manifest['commands'].append(cmd)
    manifest['generated'] = {str(p.relative_to(out)): sha(p) for p in out.rglob('*') if p.is_file()}
    if any(sha(p) != digest for p, digest in manifest['original'].items()):
        raise RuntimeError('Production source changed during build')
    (out/'manifest.json').write_text(json.dumps(manifest, indent=2)+'\n')
    return out


class Stream:
    def __init__(self, out, arm, level=1, lfe=False, vehicle=False, lookahead=0):
        self.lib = C.CDLL(str(Path(out).resolve()/arm/'probe.so'))
        lib = self.lib
        ptr = C.c_void_p
        lib.probe_create.argtypes = [ptr, C.c_size_t, C.c_int, C.c_int, C.c_int, C.c_int]
        lib.probe_create.restype = ptr
        lib.probe_free.argtypes = lib.probe_reset.argtypes = lib.probe_latency.argtypes = [ptr]
        lib.probe_process.argtypes = [ptr, ptr, C.c_size_t, ptr, ptr, ptr, ptr, ptr]
        blob = (Path(out)/'model.bin').read_bytes()
        self.handle = lib.probe_create(blob, len(blob), level, lfe, vehicle, lookahead)
        if not self.handle:
            raise ValueError('Unsupported model/config; only stock portable SMSKNET1 graph supported')
        self.latency = lib.probe_latency(self.handle)

    def close(self):
        if self.handle:
            self.lib.probe_free(self.handle); self.handle = None

    def reset(self):
        assert self.lib.probe_reset(self.handle) == 0

    def run(self, x, block=768):
        x = np.ascontiguousarray(x, dtype=np.float32)
        if x.ndim != 2 or x.shape[1] != 2 or not np.isfinite(x).all() or not 1 <= block <= 1024:
            raise ValueError('Finite stereo float input and block 1..1024 required')
        ys, ts, rs = [], [], []
        for start in range(0, len(x), block):
            z = x[start:start+block]; n = len(z)
            y = np.zeros((n, 6), np.float32); gain = np.ones(n, np.float32)
            trace = np.zeros((n, WIDTH), np.float32); rows = np.zeros((n//512+2, 1287), np.float32)
            counts = (C.c_size_t*2)()
            rc = self.lib.probe_process(self.handle, z.ctypes.data, n, y.ctypes.data, gain.ctypes.data,
                                        trace.ctypes.data, rows.ctypes.data, counts)
            if rc: raise RuntimeError(f'process returned {rc}')
            ys.append(y); ts.append(trace[:counts[0]]); rs.append(rows[:counts[1]])
        return tuple(np.concatenate(v) for v in (ys, ts, rs))


def render(out, arm, x, block=768, **settings):
    stream = Stream(out, arm, **settings)
    try:
        # Preserve leading latency and drain that many zeros; no shifting or normalization.
        return stream.run(np.pad(x, ((0, stream.latency), (0, 0))), block)
    finally:
        stream.close()


def summary(result):
    y, t, rows = result
    d = {'output_peak_by_channel': np.max(abs(y), axis=0).tolist(), 'samples': len(y), 'rows': len(rows)}
    for name in FIELDS[6:]:
        a = t[:, FIELDS.index(name)]
        d[name] = {'min': float(a.min()), 'max': float(a.max())}
    for name in ('new_linked_gain', 'new_rear_gain'):
        idx = np.flatnonzero(t[:, FIELDS.index(name)] < 1)
        d[name].update(count=len(idx), first_output_sample=int(idx[0]) if len(idx) else None)
    bound = t[:, FIELDS.index('new_linked_bus')]
    d['new_linked_bus_counts'] = {str(i): int(np.sum(bound == i)) for i in range(10)}
    return d


def compare(out, x, block=768, **settings):
    base = render(out, 'original', x, block, **settings)
    current = render(out, 'current', x, block, **settings)
    linear = render(out, 'linear', x, block, **settings)
    if not np.array_equal(base[0], current[0]):
        raise AssertionError('Instrumented current does not match original PCM exactly')
    same_rows = np.array_equal(current[2], linear[2])
    if not same_rows: raise AssertionError('NN control rows differ between laws')
    report = {'instrumentation_pcm_bit_parity': True, 'same_nn_rows': same_rows,
              'input_peak': float(np.max(abs(x))), 'block': block, 'settings': settings,
              'current': summary(current), 'linear': summary(linear),
              'max_pcm_law_delta': float(np.max(abs(current[0]-linear[0])))}
    return report, current, linear


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--out', required=True)
    p.add_argument('--input', type=Path, required=True, help='48 kHz stereo WAV; FLOAT preserved')
    p.add_argument('--model', type=Path, default=ROOT/'models/scene-masknet-v2/scene_masknet_v2.bin')
    p.add_argument('--block', type=int, default=768)
    p.add_argument('--lfe', action='store_true')
    p.add_argument('--vehicle', action='store_true')
    p.add_argument('--lookahead', type=int, choices=range(9), default=0)
    a = p.parse_args()
    import soundfile as sf
    x, sr = sf.read(a.input, dtype='float32', always_2d=True)
    if sr != 48000 or x.shape[1] != 2: p.error('Input must be stereo 48 kHz; no resampling is performed')
    out = build(a.out, model=a.model)
    report = {'input': str(a.input.resolve()), 'input_sha256': sha(a.input), 'programme_gain': 1.0,
              'model': 'stock synchronous SMSKNET1 (not R-native)', 'vocal_attack_ms': 30,
              'latency_frames': 1024+512*a.lookahead, 'normalization': 'none', 'levels': {}}
    for level, label in ((1, 'normal'), (2, 'intense')):
        r, cur, lin = compare(out, x, a.block, level=level, lfe=a.lfe, vehicle=a.vehicle, lookahead=a.lookahead)
        report['levels'][label] = r
        for arm, result in (('current', cur), ('linear', lin)):
            np.savez(out/f'{label}_{arm}.npz', pcm=result[0], guard=result[1], nn_rows=result[2])
    (out/'report.json').write_text(json.dumps(report, indent=2)+'\n')
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
