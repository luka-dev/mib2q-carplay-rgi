#!/usr/bin/env python3
"""Ideal spectral tradeoff of shared coarse vs native vocal control cells.

This is an isolated grid ceiling, not an engine render or a deployable oracle.
Known teacher vocal and residual stems supply powers on the SAME 1024/sine/256
STFT. Both arms hold each decision for two hops; coarse ties native bins with
the engine's half-even round(k/2), native unties them. Strongly centred cells
in200–4000Hz alone are scored. No neural inference, gate, smoothers, rear
transfer, guard, amplifier or acoustics. Both control-pair phases are tested;
the exact feature/mailbox/label timing still needs separate validation.
"""

import argparse
import json
from pathlib import Path

import numpy as np
import soundfile as sf
from scipy.signal import lfilter, stft

SR, NFFT, HOP = 48000, 1024, 256
FRACTIONS = (0.4, 0.6, 0.8)


def spectrum(x):
    window = np.sin(np.pi * (np.arange(NFFT) + 0.5) / NFFT)
    _, _, z = stft(np.pad(x, (NFFT, NFFT)), SR, window=window, nperseg=NFFT,
                   noverlap=NFFT-HOP, boundary=None, padded=False)
    return z.T


def pareto(voice, other):
    """Exact fractional allocation for constant-power control groups.

    Selecting a fraction q/2 of a group's max C power is realizable by the
    centre law with v=1-sqrt(1-q/2), common to every eligible cell in that group.
    """
    voice, other = np.asarray(voice, dtype='f8'), np.asarray(other, dtype='f8')
    valid = voice > 0
    voice, other = 2 * voice[valid], 2 * other[valid]
    if not len(voice):
        return dict(max_voice=0., points=[])
    order = np.argsort(-voice/(other+1e-30), kind='stable')
    v, o = voice[order], other[order]
    cv, co = np.cumsum(v), np.cumsum(o)
    points = []
    for fraction in FRACTIONS:
        target = float(cv[-1] * fraction)
        j = min(int(np.searchsorted(cv, target)), len(v)-1)
        before_v, before_o = (float(cv[j-1]), float(co[j-1])) if j else (0., 0.)
        share = float(np.clip((target-before_v)/v[j], 0, 1))
        points.append(dict(voice_fraction=fraction, voice=target,
                           instruments=before_o+share*float(o[j]), selected_groups=j+share))
    return dict(max_voice=float(cv[-1]), points=points)


def cells(x, vocals, phase):
    L, R, V = spectrum(x[:, 0]), spectrum(x[:, 1]), spectrum(vocals.mean(1))
    M = (L+R)/2
    PV, PO = np.abs(V)**2, np.abs(M-V)**2
    alpha = 1-np.exp(-HOP/(SR*.043))
    ema = lambda z: lfilter([alpha], [1, -(1-alpha)], z, axis=0)
    pl, pr, cross = ema(np.abs(L)**2), ema(np.abs(R)**2), ema(L*np.conj(R))
    cos = cross.real/(np.sqrt(pl*pr)+1e-20)
    ild = np.abs(np.log((pl+1e-20)/(pr+1e-20)))
    frequencies = np.arange(NFFT//2+1)*SR/NFFT
    band = (frequencies >= 200) & (frequencies < 4000)
    centre = np.arange(len(L))*HOP + NFFT/2-NFFT
    # The same full two-hop controls, with1s end guards in both arms.
    starts = np.arange(phase, len(L)-1, 2)
    starts = starts[(centre[starts] >= SR) & (centre[starts+1] < len(x)-SR)]
    eligible = (cos > .75) & (ild < 1.38) & band[None]
    pv, po = PV*eligible, PO*eligible
    native_v, native_o = pv[starts]+pv[starts+1], po[starts]+po[starts+1]
    bins = np.flatnonzero(band)
    native_v, native_o = native_v[:, bins], native_o[:, bins]
    mapping = np.rint(bins/2).astype(int)
    unique = np.unique(mapping)
    coarse_v = np.stack([native_v[:, mapping == b].sum(1) for b in unique], 1)
    coarse_o = np.stack([native_o[:, mapping == b].sum(1) for b in unique], 1)
    assert np.isclose(coarse_v.sum(), native_v.sum(), rtol=1e-12)
    assert np.isclose(coarse_o.sum(), native_o.sum(), rtol=1e-12)
    return native_v.ravel(), native_o.ravel(), coarse_v.ravel(), coarse_o.ravel()


def self_test():
    fine, coarse = pareto([9, 1], [1, 9]), pareto([10], [10])
    assert np.isclose(fine['max_voice'], coarse['max_voice'])
    assert np.isclose(fine['points'][0]['instruments'], 8/9)
    assert np.isclose(coarse['points'][0]['instruments'], 8)


def main(a):
    self_test()
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=False)
    pools = {phase: [[] for _ in range(4)] for phase in (0, 1)}
    tracks = []
    for path in sorted(Path(a.corpus).glob('[mr]*.wav')):
        x, sr = sf.read(path, always_2d=True)
        v, vsr = sf.read(Path(a.vocals)/(path.stem+'.vocals.wav'), always_2d=True)
        assert sr == vsr == SR
        x, v = x[:a.seconds*SR], v[:a.seconds*SR]
        assert x.shape == v.shape and len(x) > 3*SR
        gain = 10**((-16-10*np.log10(np.mean(x*x)+1e-30))/20)
        x, v = x*gain, v*gain
        record = dict(track=path.stem, frames=len(x), gain=gain,
                      teacher_vocal_to_input_power=float(np.sum(v*v)/(np.sum(x*x)+1e-30)), phases={})
        for phase in (0, 1):
            arrays = cells(x, v, phase)
            for dest, values in zip(pools[phase], arrays):
                dest.append(values)
            record['phases'][phase] = dict(native=pareto(*arrays[:2]), coarse=pareto(*arrays[2:]))
        tracks.append(record)
        (out/'tracks.json').write_text(json.dumps(tracks, indent=2)+'\n')
        print(path.stem, flush=True)
    report = dict(scope=__doc__, fractions=FRACTIONS, phases={})
    for phase, arrays in pools.items():
        values = [np.concatenate(v) for v in arrays]
        native, coarse = pareto(*values[:2]), pareto(*values[2:])
        report['phases'][phase] = dict(native=native, coarse=coarse,
            instrument_delta_percent=[100*(n['instruments']/c['instruments']-1) if c['instruments'] else None
                                      for n,c in zip(native['points'], coarse['points'])])
    (out/'summary.json').write_text(json.dumps(report, indent=2)+'\n')
    (out/'DONE').write_text('isolated spectral ceiling complete; no engine/listening verdict\n')
    print(json.dumps(report, indent=2), flush=True)


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--corpus', required=True)
    p.add_argument('--vocals', required=True)
    p.add_argument('--seconds', type=int, default=60)
    p.add_argument('--out', required=True)
    main(p.parse_args())
